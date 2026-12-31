'use strict';
//
// Server-driven slideshow orchestrator (per-display channels).
//
// One channel per `(deviceId, sessionId)`. Reusing both values joins renderers
// in lockstep; changing either creates an independent queue. A channel is
// created when the first matching session calls `slideshowConfig` and persists
// for the lifetime of the server process: when its last session leaves, it is
// *parked*
// — all timers (dwell, readiness, prefetch) stop, but the queue, cursor,
// mod tags, tag list, interval, currentId, and any held merge claim survive.
// A returning client with the same deviceId and sessionId rebinds to the parked
// channel and resumes from the same image.
//
// Cadence is gated on a readiness barrier: after a `playback` frame is sent,
// the channel waits for the *first* visible session to report `imageReady
// { id }` for the new image before starting the dwell-time interval timer.
// First-ready wins rather than all-ready: when several clients share a
// channel (two renderers using the same ids, say) the slowest must not gate the
// channel, and a client leaving mid-barrier must not wedge it. A channel with
// only hidden sessions has nothing to wait for and promotes immediately.
//
// The barrier is backed by a per-channel readiness timeout (getReadyTimeout(),
// ms; 0 disables). If no expected session reports within the budget the
// channel promotes anyway, logging the laggard session keys under
// ORCHESTRATOR_DEBUG only — a display that's powered off without ever
// reporting visibility:false rides this fallback on every frame, which is
// routine recovery, not a fault worth flooding the log over. This is
// the recovery path for a client that stays on the socket but stops reporting
// — a frozen render loop a dead-socket check would never catch. The timeout is
// per-channel, so it keys on `(deviceId, sessionId)`: one wedged display is
// promoted independently without disturbing its co-tenants. The "all hidden →
// promote immediately" short-circuit covers the case where a session
// *reported* itself hidden; the timeout covers the ones that never report.
//
// Session-scoped `present` pauses/resumes the dwell timer using a wall-clock
// deadline (`dwellDeadline`). It never resets the deadline.
//
// `displaySync` merges every channel into one for the duration of the claim.
// While merged, the driver's channel broadcasts to every session regardless
// of deviceId, and the readiness barrier waits on every visible session
// across all channels. Non-driver channels' timers are paused. The driver is
// attended while any merged session is connected, whether or not one of its
// own is.
//
// Sessions and the wire protocol — see docs/protocol.md for the full surface.
// Each WS connection can host multiple logical *sessions*, addressed by a
// per-message `sessionId`. The orchestrator's session key is `(ws, sessionId)`,
// and a single ws can have sessions in multiple channels at once. This is
// what lets one Hypnos app instance multiplex several remote-viewer
// windows over a single TCP/TLS path.
//
//   slideshowConfig { sessionId, deviceId, interval, ratio, width, height, bright, convert, modTags? }
//   setModTags      { sessionId, tags }
//   setTagList      { sessionId, listNumber }
//   requestNext     { sessionId }
//   reshuffle       { sessionId }
//   imageReady      { sessionId, id }
//   displaySync     { sessionId, enabled }
//
// Server → clients (session-scoped):
//   playback { sessionIds: [...], payload: { deviceId, mergeDriver, interval,
//                                            currentList, modTags, current,
//                                            next, upcoming[] } }
//   The `sessionIds` array carries every session on the receiving ws that
//   belongs to this channel. One frame can therefore satisfy N sessions
//   when multiple windows on one device share a connection.

const { isVideoExt } = require('@roboframe/shared');
const { randomSeed } = require('./searchQuery');

function createOrchestrator({
    search,
    getCurrentTagsList,
    getTagLists,
    getBlockedIds = () => [],
    getBlockedTags = () => [],
    // Resolves blocked tags to every tag name they cover (aliases +
    // implication antecedents) so the in-JS queue filter agrees with the
    // SQL layer about what "matches tag T" means on an unflattened library.
    expandBlockedTags = (tags) => new Set((tags || []).filter(Boolean).map(String)),
    reshuffle,
    incrementDisplayCount,
    prefetcher = null,
    imageCache = null,
    prefetchVariant = null,
    getAnimationDurationMs = null,
    getRatioWindow = null,
    getSharedTags = null,
    getReadyTimeout = null,
}) {
    // Set ORCHESTRATOR_DEBUG=1 to trace the readiness barrier: every dropped
    // `imageReady` (with the reason) and the keys a loading channel is still
    // waiting on. Quiet by default — drops are the only signal worth seeing
    // and the happy path stays silent.
    const DEBUG = !!process.env.ORCHESTRATOR_DEBUG;
    const dbg = DEBUG ? (...a) => console.log('[orchestrator]', ...a) : () => {};

    const UPCOMING_COUNT = 4;
    const MIN_QUEUE_SIZE = 1 + UPCOMING_COUNT;
    const REFILL_FETCH_SIZE = Math.max(5, MIN_QUEUE_SIZE * 2);
    const DEFAULT_INTERVAL_MS = 15000;
    const MIN_INTERVAL_MS = 2000;
    const MAX_INTERVAL_MS = 3600000;
    // How often the watchdog checks for channels that wedged in `idle` with
    // an empty queue (first refill returned nothing, transient DB error,
    // etc.) and re-attempts the refill so the slideshow recovers without
    // an external nudge.
    const IDLE_REFILL_INTERVAL_MS = 15000;
    // Consecutive readiness timeouts (zero imageReady from every expected
    // session) after which a channel stops advancing instead of promoting
    // blind. One or two timeouts are a hiccup worth riding out; a streak
    // means nobody on the channel is rendering — e.g. a display that's
    // powered off but never reported visibility:false (in-memory visibility
    // state starts over on every server restart) — and each blind advance
    // costs a broadcast, a deck bump, and prefetch image conversions for
    // pixels nobody shows. The stall parks the channel on the current frame;
    // any sign of life (imageReady, a visibility report, a session joining,
    // or a user action on the channel) resets the streak and resumes.
    const READY_TIMEOUT_STALL_STREAK = 3;

    const channels = new Map();           // encoded (deviceId, sessionId) → channel
    // Stable per-ws id used to build session keys. Stored on the ws object
    // itself — the ws is the source of truth, we don't need a separate
    // Map keeping it alive past close.
    let wsIdCounter = 0;
    function ensureWsId(ws) {
        if (!ws.__rfWsId) ws.__rfWsId = `w${++wsIdCounter}`;
        return ws.__rfWsId;
    }
    function sessionKeyOf(ws, sessionId) {
        return `${ensureWsId(ws)}:${sessionId}`;
    }

    // (ws, sessionId) → { ws, sessionId, channel, params, modTags }
    const sessionsByKey = new Map();
    // ws → Set<sessionKey>; lets us drop every session for a ws on close.
    const wsSessions = new Map();
    // Explicit renderer state is per session. Device-level presence is only a
    // compatibility fallback for clients that still report without sessionId
    // (and for visibility-only clients).
    const sessionPresence = new Map();    // sessionKey → boolean
    const devicePresence = new Map();     // deviceId → boolean
    // displaySync merge is tracked as a property of the *driver channel*,
    // not a specific ws or session. All sessions on the driver channel are
    // considered equal — any of them can release. Original claimer leaving
    // doesn't tear down the merge: the driver's audience is every merged
    // session, so it keeps running for the displays still connected and
    // parks, claim held, only once all of them have left. Only an explicit
    // displaySync {enabled:false} or process shutdown releases it.
    let mergeDriverChannel = null;

    // Shared-tag-selection mode (config: server.slideshow.sharedTags). When
    // enabled the active tag-list index and the mod tags are a single global
    // selection that every channel shares, regardless of deviceId — distinct
    // from displaySync, which merges *playback frames* but leaves each
    // channel's query alone. Here the queries themselves converge: the
    // per-channel currentTagsList / modTags getters and setters are
    // short-circuited to read and write these globals instead. Read live via
    // getSharedTags() so a config hot-reload can flip the mode without a
    // restart. Seeded from the same source a fresh channel would use.
    function sharedTagsEnabled() {
        return !!(getSharedTags && getSharedTags());
    }
    let sharedTagsList = (() => {
        const n = Number(getCurrentTagsList ? getCurrentTagsList() : 0);
        return Number.isFinite(n) && n >= 0 ? n : 0;
    })();
    let sharedModTags = [];

    // The tag-list index / mod tags a channel's query should actually use:
    // the shared globals when shared mode is on, otherwise the channel's own.
    function effectiveTagsList(channel) {
        return sharedTagsEnabled() ? sharedTagsList : channel.currentTagsList;
    }
    function effectiveModTags(channel) {
        return sharedTagsEnabled() ? sharedModTags : (channel.modTags || []);
    }

    function channelKeyOf(deviceId, sessionId) {
        return JSON.stringify([deviceId, sessionId]);
    }

    function makeChannel(channelId, deviceId, sessionId) {
        return {
            channelId,
            deviceId,
            sessionId,
            // sessionKey → { ws, sessionId, params, modTags } (modTags also
            // mirrored on `channel.modTags` — last-write-wins, see register).
            sessions: new Map(),
            queue: [],                   // [{ id, ext }]
            // Paging position in the search layer; null means the head of
            // this channel's own ordering of the deck (see `seed`).
            cursor: null,
            // The channel's ordering of the deck: the search layer ranks
            // posts by a hash of (id, seed), so each channel walks its own
            // permutation of whichever tier is least-seen. Channels coming
            // up together — every window after a server restart, every
            // channel requeried by a shared-tags switch — therefore open on
            // different posts and never share a sequence, even when the
            // whole deck has been seen the same number of times. Re-rolled
            // every lap so one channel doesn't repeat its own order either.
            // Deterministic queries ignore it (they page by cursor.offset).
            seed: randomSeed(),
            modTags: [],
            // Index into getTagLists() that this channel uses for its base
            // tags. Per-channel so two displays can run different lists
            // independently; defaults to whatever getCurrentTagsList() seeds
            // (0 in production, anything tests pass).
            currentTagsList: (() => {
                const n = Number(getCurrentTagsList ? getCurrentTagsList() : 0);
                return Number.isFinite(n) && n >= 0 ? n : 0;
            })(),
            interval: DEFAULT_INTERVAL_MS,
            currentId: null,
            // Longest media duration (ms) any session reported for the
            // current image via `imageReady`. Images report nothing; a video
            // reports its clip length. The dwell time is max(interval,
            // currentDurationMs) — a clip shorter than the interval loops
            // until the interval elapses, a longer clip delays the advance
            // until it has played through once. Reset to 0 on every commit.
            currentDurationMs: 0,
            // Readiness barrier for the current image. expectedReady is
            // the set of sessionKeys snapshotted when we last advanced;
            // ready accumulates as those sessions send `imageReady`. Hidden
            // sessions are auto-included so they don't stall the barrier.
            expectedReady: new Set(),
            ready: new Set(),
            phase: 'idle',               // 'idle' | 'loading' | 'displaying'
            timer: null,
            // Wall-clock deadline for the dwell timer. Set when entering
            // 'displaying'; survives visibility-driven pauses.
            dwellDeadline: null,
            // Readiness-barrier fallback. Armed when entering 'loading' with a
            // non-empty expectedReady; cleared on promote. If it fires the
            // channel promotes without the laggards (see armReadyTimer). A
            // hidden device leaves 'loading' via the empty-expectedReady
            // promote, so this never needs to pause for visibility.
            readyDeadline: null,
            readyTimer: null,
            // Consecutive readiness timeouts with zero reports — see
            // READY_TIMEOUT_STALL_STREAK. Survives commits (an autonomous
            // re-commit must not launder an unresponsive display back to a
            // fresh streak); cleared only by markAlive().
            readyTimeoutStreak: 0,
            // In-flight refill promise; coalesces concurrent refillQueue
            // callers onto a single search round-trip.
            refillPromise: null,
            // Bumped whenever the query context changes (modTags / tagList /
            // explicit clearAndRefill). Any in-flight refill that captured an
            // older generation discards its results instead of polluting the
            // freshly-cleared queue with stale-query rows.
            refillGen: 0,
            // Id of the post this channel last counted a view for. A view is
            // credited only when a *present* screen confirms it rendered the
            // post (first accepted `imageReady`), not merely when the server
            // broadcasts it — so dark-advanced, dark-displayed, or
            // readiness-timeout (unacknowledged) posts never inflate the count.
            lastCountedId: null,
            // True between the last session leaving and the next one
            // arriving. While parked, timers stay stopped (no wasted DB
            // / prefetch / readiness work) but every other piece of
            // state is preserved verbatim for the eventual reconnect.
            parked: false,
        };
    }

    function getOrCreateChannel(channelId, deviceId, sessionId) {
        let ch = channels.get(channelId);
        if (!ch) {
            ch = makeChannel(channelId, deviceId, sessionId);
            channels.set(channelId, ch);
        }
        return ch;
    }

    function isMergeActive() {
        return mergeDriverChannel !== null;
    }

    function fallbackDevicePresent(deviceId) {
        // Default to present; only an explicit `present: false` (or, for a
        // visibility-only client, `visible: false`) resolved by the broker pauses.
        return devicePresence.get(deviceId) !== false;
    }

    function sessionPresent(sessionKey) {
        const sess = sessionsByKey.get(sessionKey);
        if (!sess) return true;
        if (sessionPresence.has(sessionKey)) return sessionPresence.get(sessionKey) !== false;
        return fallbackDevicePresent(sess.channel.deviceId);
    }

    function channelActive(channel) {
        if (isMergeActive() && channel === mergeDriverChannel) {
            const targets = broadcastTargets(channel);
            return targets.length === 0
                ? fallbackDevicePresent(channel.deviceId)
                : targets.some(sessionPresent);
        }
        if (channel.sessions.size === 0) return fallbackDevicePresent(channel.deviceId);
        return Array.from(channel.sessions.keys()).some(sessionPresent);
    }

    function snapshot(channel) {
        const upcoming = channel.queue.slice(1, 1 + UPCOMING_COUNT);
        return {
            deviceId: channel.deviceId,
            mergeDriver: isMergeActive() ? mergeDriverChannel.deviceId : null,
            interval: channel.interval,
            currentList: effectiveTagsList(channel),
            modTags: effectiveModTags(channel).slice(),
            current: channel.queue[0] || null,
            next: upcoming[0] || null,
            upcoming,
        };
    }

    // Targets for a channel's playback frame. While merged, the driver
    // channel's frame goes to every session across all channels; non-driver
    // channels are silenced (their members hear the driver instead).
    function broadcastTargets(channel) {
        if (isMergeActive()) {
            if (channel !== mergeDriverChannel) return [];
            const all = [];
            for (const c of channels.values()) {
                for (const key of c.sessions.keys()) all.push(key);
            }
            return all;
        }
        return Array.from(channel.sessions.keys());
    }

    function expectedReadersFor(channel) {
        // Absent sessions are auto-ready: their displays won't render
        // while absent, so demanding an imageReady from them would stall
        // the channel forever — there's no timeout to bail it out.
        const targets = broadcastTargets(channel).filter(sessionPresent);
        return new Set(targets);
    }

    // Group session keys by their owning ws so a single send call
    // delivers one playback frame per ws (carrying every sessionId on
    // that ws that belongs to this channel).
    function groupKeysByWs(keys) {
        const byWs = new Map();
        for (const key of keys) {
            const sess = sessionsByKey.get(key);
            if (!sess) continue;
            let arr = byWs.get(sess.ws);
            if (!arr) { arr = []; byWs.set(sess.ws, arr); }
            arr.push(sess.sessionId);
        }
        return byWs;
    }

    function broadcastPlayback(channel) {
        const targets = broadcastTargets(channel);
        if (targets.length === 0) return;
        const payload = snapshot(channel);
        // NB: view counting is NOT done here. Broadcasting a post doesn't mean
        // any present screen showed it (dark display, readiness timeout, a
        // channel whose only sessions are absent). The count is credited in
        // notifyImageReady, on the first render confirmation from a present
        // screen — see `lastCountedId`.
        const byWs = groupKeysByWs(targets);
        for (const [ws, sessionIds] of byWs) {
            const data = JSON.stringify({ action: 'playback', sessionIds, payload });
            try { ws.send(data); } catch (_) { /* socket gone */ }
        }
    }

    function sendPlaybackTo(sessionKey, channel) {
        const sess = sessionsByKey.get(sessionKey);
        if (!sess) return;
        try {
            sess.ws.send(JSON.stringify({
                action: 'playback',
                sessionIds: [sess.sessionId],
                payload: snapshot(channel),
            }));
        } catch (_) { /* socket gone */ }
    }

    // The ±window the server expands a bare aspect-ratio advert into. Clients
    // send their raw `width/height`; the server owns the tolerance so it can
    // be tuned in one place without reshipping every client. The value comes
    // from config via `getRatioWindow` and is read live on every query, so a
    // config edit takes effect without a restart. `0` disables aspect-ratio
    // matching entirely; other invalid / out-of-range values fall back to the
    // default.
    const DEFAULT_RATIO_WINDOW = 0.15;
    function ratioWindow() {
        const v = Number(getRatioWindow ? getRatioWindow() : DEFAULT_RATIO_WINDOW);
        return Number.isFinite(v) && v >= 0 && v < 1 ? v : DEFAULT_RATIO_WINDOW;
    }

    // Resolve a session's ratio advert into { center, lo, hi }. The preferred
    // form is a bare aspect-ratio number (e.g. 1.78) which the server expands
    // by ±ratioWindow(). A legacy `"lo..hi"` range string is honored as-is —
    // its window was already baked in by an older client. Returns null for a
    // missing or malformed advert, or when ratioWindow() is 0 (filtering off).
    function parseRatioAdvert(raw) {
        const w = ratioWindow();
        if (w === 0) return null;
        const expand = (r) => ({ center: r, lo: r * (1 - w), hi: r * (1 + w) });
        if (typeof raw === 'number') {
            return Number.isFinite(raw) && raw > 0 ? expand(raw) : null;
        }
        if (typeof raw !== 'string') return null;
        const m = raw.match(/^(-?\d+(?:\.\d+)?)\.\.(-?\d+(?:\.\d+)?)$/);
        if (m) {
            const lo = Number(m[1]), hi = Number(m[2]);
            if (!Number.isFinite(lo) || !Number.isFinite(hi) || lo > hi) return null;
            return { center: (lo + hi) / 2, lo, hi };
        }
        const num = Number(raw);
        return Number.isFinite(num) && num > 0 ? expand(num) : null;
    }

    // Pick a single session's ratio advert for the channel: the one whose
    // range is centered closest to square (1.0). Each client sends a window
    // around its own aspect ratio (width/height), so on a channel with
    // mixed-orientation windows — a landscape and a portrait, say —
    // intersecting their ranges would collapse to empty and drop the filter
    // entirely. Choosing the most-square advertiser instead keeps a usable
    // constraint that crops acceptably on every window. Sessions without a
    // ratio claim are unconstrained and don't participate; returns null when
    // none advertise one.
    function channelRatioClause(channel) {
        let best = null, bestDist = Infinity;
        for (const sess of channel.sessions.values()) {
            const adv = parseRatioAdvert(sess.params && sess.params.ratio);
            if (!adv) continue;
            const dist = Math.abs(adv.center - 1);
            if (dist < bestDist) {
                bestDist = dist;
                best = adv;
            }
        }
        if (!best) return null;
        return `ratio:${best.lo.toFixed(2)}..${best.hi.toFixed(2)}`;
    }

    function buildQuery(channel) {
        const lists = getTagLists();
        const idx = effectiveTagsList(channel);
        const baseTags = Array.isArray(lists[idx]) ? lists[idx].slice() : [];
        const ratioClause = channelRatioClause(channel);
        const all = baseTags.concat(effectiveModTags(channel));
        if (ratioClause) all.push(ratioClause);
        return all.filter(Boolean).join(' ');
    }

    function isPostBlocked(post, blockedIdSet, blockedTagSet) {
        if (blockedIdSet.has(Number(post._id))) return true;
        if (blockedTagSet.size === 0) return false;
        const tags = Array.isArray(post.tags) ? post.tags : [];
        for (const tag of tags) {
            if (blockedTagSet.has(String(tag))) return true;
        }
        return false;
    }

    // Posts sitting in another live channel's queue are about to appear on
    // that screen. Keeping them off this channel's pages makes displays that
    // draw from the same deck leapfrog through the last of a least-seen tier
    // instead of converging on the same slice of it. Parked channels don't
    // count — nobody is watching them, and their queues would otherwise hold
    // posts back from every other display for the life of the process.
    function queuedElsewhere(channel) {
        const ids = [];
        for (const other of channels.values()) {
            if (other === channel || other.parked) continue;
            for (const entry of other.queue) ids.push(entry.id);
        }
        return ids;
    }

    function refillQueue(channel, opts = {}) {
        if (channel.refillPromise) return channel.refillPromise;
        const minSize = opts.minSize ?? MIN_QUEUE_SIZE;
        if (channel.queue.length >= minSize) return Promise.resolve();
        const p = runRefill(channel, opts).finally(() => { channel.refillPromise = null; });
        channel.refillPromise = p;
        return p;
    }

    async function runRefill(channel, { minSize = MIN_QUEUE_SIZE, fetchSize = REFILL_FETCH_SIZE } = {}) {
        const startedEmpty = channel.queue.length === 0;
        let totalResults = 0;
        let lastQuery = '';
        try {
            let attempts = 0;
            let wrapped = false;
            while (channel.queue.length < minSize && attempts < 6) {
                const q = buildQuery(channel);
                lastQuery = q;
                const gen = channel.refillGen;
                // The blocklist rides along so blocked posts are excluded in
                // SQL: a blocked post's display_count never moves, so left in
                // the deck it would pin the least-seen tier and waste page
                // rows the filter below drops anyway. The in-JS filter stays
                // as the backstop for a data.json edit landing mid-refill.
                const { results, nextCursor } = await search.runSearch({
                    q, cursor: channel.cursor || { seed: channel.seed }, limit: fetchSize,
                    blockedIds: getBlockedIds() || [],
                    blockedTags: getBlockedTags() || [],
                    excludeIds: queuedElsewhere(channel),
                });
                // If clearAndRefill ran while we were awaiting, the query
                // context has changed under us — drop these results instead
                // of pushing stale-query rows into the cleared queue.
                if (channel.refillGen !== gen) return;
                totalResults += results.length;
                const beforeLen = channel.queue.length;
                const present = new Set(channel.queue.map((e) => e.id));
                const blockedIdSet = new Set((getBlockedIds() || []).map(Number));
                const blockedTagSet = expandBlockedTags(getBlockedTags() || []);
                for (const post of results) {
                    if (!post || !post._id) continue;
                    const id = Number(post._id);
                    if (present.has(id)) continue;
                    if (isPostBlocked(post, blockedIdSet, blockedTagSet)) continue;
                    present.add(id);
                    // Carry the indexed video duration so the dwell can cover
                    // a clip that outruns the interval without waiting on a
                    // client to demux it — the live-transcoded fragmented MP4
                    // has no duration in its header. Images index duration 0.
                    const entry = { id, ext: String(post.file_ext || '') };
                    const durSec = Number(post.duration) || 0;
                    if (durSec > 0) entry.durationMs = Math.round(durSec * 1000);
                    channel.queue.push(entry);
                }
                const added = channel.queue.length - beforeLen;
                // A new lap — the walk ran off the deck's end, or climbed
                // into the next tier because the one it was on is spent —
                // gets a new ordering, so the sequence a viewer sees never
                // repeats from lap to lap. Restarting at the new order's
                // head is what least-seen-first wants here anyway: the tier
                // the cursor climbed into is the deck's least-seen one now,
                // and if it isn't, the stale-cursor guard would have sent
                // the walk back to the head on the next page regardless.
                const prevDc = channel.cursor ? Number(channel.cursor.dc) || 0 : null;
                const newLap = !nextCursor || (prevDc !== null && (Number(nextCursor.dc) || 0) > prevDc);
                if (newLap) channel.seed = randomSeed();
                channel.cursor = newLap ? null : nextCursor;
                attempts += 1;

                if (added === 0 && !channel.cursor) break;
                if (!channel.cursor) {
                    if (wrapped) break;
                    wrapped = true;
                }
            }
        } catch (err) {
            console.warn(`[orchestrator] refill failed (${channel.deviceId}): ${err.message}`);
        }
        // Surface "no matches" for an active tag query so the user can tell a
        // stuck slideshow apart from a typo'd tag set. Only fire when we
        // started from an empty queue *and* the query returned zero rows.
        if (startedEmpty && totalResults === 0 && lastQuery && channel.queue.length === 0) {
            console.warn(`[orchestrator] search returned 0 results (${channel.deviceId}): q="${lastQuery}"`);
            broadcastSearchEmpty(channel, lastQuery);
        }
    }

    function broadcastSearchEmpty(channel, query) {
        const targets = broadcastTargets(channel);
        if (targets.length === 0) return;
        const byWs = groupKeysByWs(targets);
        for (const [ws, sessionIds] of byWs) {
            const data = JSON.stringify({ action: 'searchEmpty', sessionIds, payload: { query } });
            try { ws.send(data); } catch (_) { /* socket gone */ }
        }
    }

    async function clearAndRefill(channel) {
        channel.queue.length = 0;
        channel.cursor = null;
        // A fresh ordering too: in shared-tags mode every channel is
        // requeried at once, and restarting them all at the head of their
        // previous orderings of the new deck would still line up any that
        // happened to agree.
        channel.seed = randomSeed();
        channel.refillGen += 1;
        // Wait for any in-flight refill to drain so its (aborted) results
        // can't race ahead of ours. The gen bump above guarantees that
        // refill's results have been discarded.
        if (channel.refillPromise) {
            try { await channel.refillPromise; } catch (_) { /* errors already logged */ }
        }
        return refillQueue(channel);
    }

    function clearReadiness(channel) {
        channel.expectedReady = new Set();
        channel.ready = new Set();
    }

    function stopDwellTimer(channel) {
        if (channel.timer) {
            clearTimeout(channel.timer);
            channel.timer = null;
        }
    }

    // Readiness-barrier budget in ms. 0 (or a missing/invalid getter) disables
    // the fallback, restoring the park-forever-until-a-report behaviour. Read
    // live so a config hot-reload takes effect on the next loading phase.
    function readyTimeoutMs() {
        const v = Number(getReadyTimeout ? getReadyTimeout() : 0);
        return Number.isFinite(v) && v > 0 ? v : 0;
    }

    function stopReadyTimer(channel) {
        if (channel.readyTimer) {
            clearTimeout(channel.readyTimer);
            channel.readyTimer = null;
        }
        channel.readyDeadline = null;
    }

    // Arm the readiness fallback for a channel that just entered 'loading'.
    // No-op when the timeout is disabled or there's nothing to wait on (an
    // empty expectedReady promotes immediately on its own). The deadline is
    // absolute from loading-start and is not extended when a session joins or
    // leaves mid-barrier — a flapping client must not be able to postpone the
    // fallback indefinitely.
    function armReadyTimer(channel) {
        stopReadyTimer(channel);
        const ms = readyTimeoutMs();
        if (!ms) return;
        if (channel.phase !== 'loading') return;
        if (channel.expectedReady.size === 0) return;
        channel.readyDeadline = Date.now() + ms;
        channel.readyTimer = setTimeout(() => {
            channel.readyTimer = null;
            channel.readyDeadline = null;
            if (channel.phase !== 'loading') return;
            channel.readyTimeoutStreak += 1;
            if (channel.readyTimeoutStreak >= READY_TIMEOUT_STALL_STREAK) {
                // Park in 'loading' with the barrier armed: an accepted
                // imageReady (or any markAlive trigger) resumes from here.
                const msg = `[orchestrator] display unresponsive (${channel.deviceId}): ${channel.readyTimeoutStreak} readiness timeouts in a row; pausing cadence until a session reports`;
                if (channel.readyTimeoutStreak === READY_TIMEOUT_STALL_STREAK) console.warn(msg);
                else dbg(msg);
                return;
            }
            const waiting = Array.from(channel.expectedReady).filter((k) => !channel.ready.has(k));
            // dbg, not warn: a display that's powered off without reporting
            // visibility:false hits this every frame, flooding the log with
            // lines that describe normal recovery, not a fault.
            dbg(`readiness timeout (${channel.deviceId}): no imageReady for id=${channel.currentId} within ${ms}ms; promoting without {${waiting.join(',')}}`);
            promoteToDisplaying(channel);
        }, ms);
    }

    // A live signal from the channel's audience: a session (re)joined, an
    // imageReady landed, a visibility report arrived, or a user drove the
    // channel. Clears the unresponsive streak so the readiness fallback
    // promotes again; the caller's own path (startTimerIfReady, a
    // commitCurrent, an advance) is what actually gets a stalled channel
    // moving.
    function markAlive(channel) {
        channel.readyTimeoutStreak = 0;
    }

    function scheduleDwell(channel) {
        stopDwellTimer(channel);
        if (!channelActive(channel)) return;
        if (!channel.dwellDeadline) return;
        const remaining = channel.dwellDeadline - Date.now();
        if (remaining <= 0) {
            advance(channel);
            return;
        }
        channel.timer = setTimeout(() => {
            channel.timer = null;
            advance(channel);
        }, remaining);
    }

    function startTimerIfReady(channel) {
        if (channel.phase !== 'loading') return;
        // First-ready wins: a single visible session reporting `imageReady`
        // starts the dwell timer. Requiring *every* session to report wedged
        // the channel whenever clients mixed on one deviceId (e.g. a web kiosk
        // and Hypnos) reported at different speeds or one left
        // mid-barrier. An empty expected set (all hidden) promotes too —
        // there's no one to wait for. `ready` is always a subset of
        // `expectedReady` (notifyImageReady gates on it), so a non-empty
        // `ready` means at least one expected reader is in.
        if (channel.expectedReady.size === 0 || channel.ready.size > 0) {
            promoteToDisplaying(channel);
            return;
        }
        dbg(`channel ${channel.deviceId} waiting for first imageReady from {${Array.from(channel.expectedReady).join(',')}} for id=${channel.currentId}`);
    }

    // The longest any of the channel's displays plays of one video: the largest
    // `videoMaxSeconds` among the present sessions, or no cap (Infinity) as
    // soon as one of them plays clips whole.
    function videoCapMs(channel) {
        const targets = broadcastTargets(channel);
        const present = targets.filter(sessionPresent);
        let cap = 0;
        for (const key of present.length ? present : targets) {
            const seconds = sessionsByKey.get(key)?.params?.videoMaxSeconds;
            if (!(seconds > 0)) return Infinity;
            cap = Math.max(cap, seconds * 1000);
        }
        return cap || Infinity;
    }

    function promoteToDisplaying(channel) {
        stopReadyTimer(channel);
        channel.phase = 'displaying';
        // A video longer than the interval delays the advance until it has
        // played through; a shorter video (or any image) dwells for the
        // configured interval. currentDurationMs is seeded from the indexed
        // duration in commitCurrent and can be raised by a client's imageReady.
        // Displays that all play a trimmed encode have nothing left to show
        // past the cap, so the dwell doesn't wait out the rest of the clip.
        // An animated post has no indexed length, and what a display reports for
        // one is the encode's, which may be repeated or still growing; the
        // server knows the animation's own from having opened it.
        const lengthMs = (getAnimationDurationMs && getAnimationDurationMs(channel.currentId))
            || channel.currentDurationMs || 0;
        const clipMs = Math.min(lengthMs, videoCapMs(channel));
        const dwell = Math.max(MIN_INTERVAL_MS, channel.interval, clipMs);
        channel.dwellDeadline = Date.now() + dwell;
        scheduleDwell(channel);
    }

    async function advance(channel) {
        if (channel.queue.length > 0) channel.queue.shift();
        if (channel.queue.length > 0) {
            commitCurrent(channel);
            // Refill in the background while the next frame is already on
            // screen; a slow search must not freeze a channel that still has
            // queued items ready to show.
            void refillQueue(channel);
            return;
        }
        await refillQueue(channel);
        commitCurrent(channel);
    }

    // Warm the per-channel cache with the exact variants the channel's
    // sessions will request next. Bounded by interval-adaptive depth, so
    // a 2s slideshow gets the next 4 images converted in the background
    // while a 30s slideshow only bothers with the next one.
    function schedulePrefetch(channel) {
        if (!prefetcher || !prefetchVariant || !imageCache) return;
        if (!channel || channel.sessions.size === 0) return;
        if (channel.phase === 'idle' || channel.queue.length <= 1) return;
        // No one present → nothing's rendering, don't burn CPU warming bytes
        // no one will ask for (a dark-advancing channel included).
        if (!channelActive(isMergeActive() ? mergeDriverChannel : channel)) return;
        // While merged, every audience channel's sessions are mirroring the
        // driver's playback — they'll all be requesting the driver-channel's
        // upcoming IDs. Walk every session, but only run from the driver's queue.
        const driverChannel = isMergeActive() ? mergeDriverChannel : channel;
        if (driverChannel !== channel && isMergeActive() && channel !== mergeDriverChannel) return;
        const interval = Math.max(MIN_INTERVAL_MS, driverChannel.interval || DEFAULT_INTERVAL_MS);
        const depth = Math.max(1, Math.min(UPCOMING_COUNT, Math.ceil(15000 / interval)));
        const upcoming = driverChannel.queue.slice(1, 1 + depth);
        if (upcoming.length === 0) return;

        // Distinct variants across every visible session participating in
        // this channel's playback. While merged, that's every session across
        // every channel; otherwise just this channel's sessions.
        const variantList = [];
        const seen = new Set();
        const sessionPools = isMergeActive()
            ? Array.from(channels.values()).map((c) => c.sessions)
            : [driverChannel.sessions];
        for (const pool of sessionPools) {
            for (const [key, sess] of pool) {
                if (!sessionPresent(key)) continue;
                const p = sess.params || {};
                const v = {
                    convert: !!p.convert,
                    bright: !!p.bright,
                    lowmem: !!p.lowmem,
                    gif: !!p.gif,
                    width: Number(p.width) || 3840,
                    height: Number(p.height) || 2160,
                    // What the display trims and repeats clips to; an animated
                    // post is one.
                    videoMaxSeconds: Number(p.videoMaxSeconds) || 0,
                };
                const sig = `s${v.videoMaxSeconds}c${v.convert ? 1 : 0}b${v.bright ? 1 : 0}l${v.lowmem ? 1 : 0}g${v.gif ? 1 : 0}w${v.width}h${v.height}`;
                if (seen.has(sig)) continue;
                seen.add(sig);
                variantList.push(v);
            }
        }
        if (variantList.length === 0) return;

        for (const entry of upcoming) {
            const id = Number(entry.id);
            if (!Number.isFinite(id) || id <= 0) continue;
            // Videos stream from disk on demand — prefetching them would just
            // pull a ~100MB blob into a cache the streaming path doesn't use.
            if (isVideoExt(entry.ext)) continue;
            for (const v of variantList) {
                const parts = { id, ...v };
                const key = imageCache.keyOf(parts);
                if (imageCache.peek(key)) continue;
                prefetcher.schedule({
                    key,
                    run: () => prefetchVariant(parts),
                });
            }
        }
    }

    function commitCurrent(channel) {
        const current = channel.queue[0] || null;
        channel.currentId = current ? current.id : null;
        // Seed the dwell from the indexed duration so a video plays through
        // even before (or without) a client reporting its length. A client's
        // imageReady can still raise this via Math.max in notifyImageReady —
        // e.g. a cached replay where the client demuxes the real duration, or
        // a library that indexed duration 0.
        channel.currentDurationMs = Number(current && current.durationMs) || 0;
        clearReadiness(channel);
        channel.expectedReady = expectedReadersFor(channel);
        channel.dwellDeadline = null;
        stopDwellTimer(channel);
        stopReadyTimer(channel);
        if (channel.currentId === null) {
            channel.phase = 'idle';
            broadcastPlayback(channel);
            return;
        }
        channel.phase = 'loading';
        broadcastPlayback(channel);
        schedulePrefetch(channel);
        if (channel.expectedReady.size === 0) {
            // No visible readers — short-circuit straight to displaying so
            // the channel's wall-clock keeps advancing even when every
            // display on the channel is dark.
            promoteToDisplaying(channel);
        } else {
            // Wait for the first `imageReady`, but arm the readiness fallback
            // so a client that stays connected yet never reports can't park
            // the channel here forever.
            armReadyTimer(channel);
        }
    }

    // ----- public API ------------------------------------------------------

    function register(ws, sessionId, payload = {}) {
        if (typeof sessionId !== 'string' || !sessionId) {
            console.warn('[orchestrator] slideshowConfig without sessionId; ignoring');
            return;
        }
        const deviceId = String(payload.deviceId || '');
        if (!deviceId) {
            console.warn('[orchestrator] slideshowConfig without deviceId; ignoring');
            return;
        }
        const channelId = channelKeyOf(deviceId, sessionId);
        const key = sessionKeyOf(ws, sessionId);
        const existing = sessionsByKey.get(key);
        // Move session between channels if its stable device identity changed.
        if (existing && existing.channel.channelId !== channelId) {
            removeSession(key);
        }
        const channel = getOrCreateChannel(channelId, deviceId, sessionId);
        // Reconnect to a parked channel: queue / modTags / interval /
        // currentId / merge claim are all still here from last time.
        // Any stale dwellDeadline is invalidated below by commitCurrent's
        // reset path, so the slideshow restarts the readiness barrier
        // for the same image rather than firing immediately.
        channel.parked = false;
        markAlive(channel);
        const sess = sessionsByKey.get(key) || { ws, sessionId, channel, modTags: [] };
        sess.ws = ws;
        sess.sessionId = sessionId;
        sess.channel = channel;
        const hadPrevParams = !!sess.params;
        const prevRatio = sess.params ? sess.params.ratio : null;
        sess.params = {
            interval: clampInterval(payload.interval),
            ratio: payload.ratio || null,
            width: numberOrNull(payload.width),
            height: numberOrNull(payload.height),
            bright: !!payload.bright,
            convert: !!payload.convert,
            lowmem: !!payload.lowmem,
            gif: !!payload.gif,
            videoMaxSeconds: numberOrNull(payload.videoMaxSeconds),
        };
        // Only treat ratio as "changed" if this is a re-register of an
        // existing session whose ratio is actually different. On first
        // register prevRatio is null by construction; treating that as a
        // change triggers a clearAndRefill on every initial join, which
        // races the first-session refillQueue → commitCurrent path.
        const ratioChanged = hadPrevParams && prevRatio !== sess.params.ratio;
        if (Array.isArray(payload.modTags)) {
            sess.modTags = payload.modTags.map(String).filter(Boolean);
        }
        sessionsByKey.set(key, sess);
        channel.sessions.set(key, sess);
        let wsKeys = wsSessions.get(ws);
        if (!wsKeys) { wsKeys = new Set(); wsSessions.set(ws, wsKeys); }
        wsKeys.add(key);

        // Last-write-wins on per-channel knobs. Renderers that deliberately
        // reuse the same deviceId + sessionId are expected to agree.
        channel.interval = sess.params.interval;
        if (sess.modTags.length) channel.modTags = sess.modTags.slice();

        const isFirstSession = channel.sessions.size === 1;
        // While merged, point the new session at the driver channel's
        // playback so it joins the merged audience immediately.
        const playbackSource = isMergeActive() ? mergeDriverChannel : channel;
        sendPlaybackTo(key, playbackSource);

        if (isFirstSession) {
            if (channel.queue.length === 0) {
                refillQueue(channel).then(() => {
                    if (isMergeActive() && channel !== mergeDriverChannel) return;
                    commitCurrent(channel);
                });
            } else if (!isMergeActive() || channel === mergeDriverChannel) {
                commitCurrent(channel);
            }
        }
        const target = isMergeActive() ? mergeDriverChannel : channel;
        if (target !== channel && target.parked) {
            // The first merged display back to a merge nobody was watching:
            // resume the driver's cadence, as its own first session would.
            target.parked = false;
            markAlive(target);
            if (target.queue.length === 0) {
                refillQueue(target).then(() => {
                    if (mergeDriverChannel === target) commitCurrent(target);
                });
            } else {
                commitCurrent(target);
            }
        } else if (!isFirstSession || target !== channel) {
            // Existing channel, or a running merge — fold the new session
            // into the readiness barrier for the current image if we're
            // still loading and the session is present.
            if (target.phase === 'loading' && sessionPresent(key)) {
                target.expectedReady.add(key);
            }
            // New session's variant fingerprint may be unseen — warm the
            // upcoming queue for it now rather than waiting for the next
            // commitCurrent.
            schedulePrefetch(target);
        }

        // Ratio is folded into the channel query (see channelRatioClause);
        // when a re-register changes a session's ratio (e.g. visionOS window
        // resize), the existing queue is stale and must be redrawn against
        // the new constraint. Skip while merged — non-driver channels are
        // dormant and refilling would just discard their work.
        if (ratioChanged && (!isMergeActive() || channel === mergeDriverChannel)) {
            clearAndRefill(channel).then(() => commitCurrent(channel));
        }
    }

    function removeSession(key) {
        const sess = sessionsByKey.get(key);
        if (!sess) return;
        const { ws, channel } = sess;
        // While merged, the session was part of the driver's audience: the
        // driver channel is the one whose cadence this departure affects.
        const target = isMergeActive() ? mergeDriverChannel : channel;
        const wasActive = channelActive(target);
        sessionsByKey.delete(key);
        sessionPresence.delete(key);
        channel.sessions.delete(key);
        for (const c of new Set([channel, target])) {
            c.expectedReady.delete(key);
            c.ready.delete(key);
        }
        const wsKeys = wsSessions.get(ws);
        if (wsKeys) {
            wsKeys.delete(key);
            if (wsKeys.size === 0) wsSessions.delete(ws);
        }
        // A non-driver channel is dormant for the merge's duration; with its
        // last session gone it is parked for when the merge ends.
        if (channel !== target && channel.sessions.size === 0) channel.parked = true;
        if (broadcastTargets(target).length === 0) {
            // Last of the audience left — park the channel. Every timer
            // stops so no DB/prefetch/dwell work runs while no one's
            // listening, but queue / modTags / interval / currentId / merge
            // claim are preserved verbatim. The next register() for this
            // deviceId rebinds to the same channel and resumes from the
            // same image; no slideshowConfig replay needed for state. The
            // driver of a merge parks only once every merged display has
            // left: the claimer leaving alone doesn't stop the others.
            stopDwellTimer(target);
            stopReadyTimer(target);
            target.parked = true;
            if (wasActive) darkAdvance(target).catch(() => {});
        } else if (target.phase === 'loading') {
            // Disconnect during the readiness barrier — re-check now that
            // the expected set is smaller.
            startTimerIfReady(target);
        }
    }

    /// Drop a single session from this ws (per-sessionId teardown).
    function unregisterSession(ws, sessionId) {
        if (typeof sessionId !== 'string' || !sessionId) return;
        const key = sessionKeyOf(ws, sessionId);
        removeSession(key);
    }

    /// Drop every session attached to a ws (typically called from the
    /// broker's `close` handler).
    function unregister(ws) {
        const wsKeys = wsSessions.get(ws);
        if (!wsKeys) return;
        // Iterate over a copy — removeSession mutates wsKeys via the
        // sessionsByKey deletion path.
        for (const key of Array.from(wsKeys)) removeSession(key);
        // Note: a ws closing does NOT release a held merge claim. The
        // driver channel parks (timers stopped) and keeps the claim so
        // a reconnect resumes the merged display layout. The only
        // automatic release is close() at process shutdown; otherwise
        // some session on the driver channel must explicitly disable
        // displaySync.
    }

    // Requery every channel against the current selection inputs and re-commit
    // each. Used by the shared-tag setters: one selection change has to fan out
    // to all channels at once, not just the caller's.
    function clearAndRefillAll() {
        for (const ch of channels.values()) {
            clearAndRefill(ch).then(() => commitCurrent(ch));
        }
    }

    function setModTags(ws, sessionId, tags) {
        const key = sessionKeyOf(ws, sessionId);
        const sess = sessionsByKey.get(key);
        if (!sess) return;
        const channel = sess.channel;
        markAlive(channel);
        sess.modTags = Array.isArray(tags) ? tags.map(String).filter(Boolean) : [];
        // While merged, only sessions on the driver channel can change
        // mod tags. Audience channels are borrowed and shouldn't override
        // what the driver channel set. Within the driver channel any
        // session can change them — all sessions are equal peers.
        if (isMergeActive() && channel !== mergeDriverChannel) return;
        if (sharedTagsEnabled()) {
            // Shared mode: mod tags are one global selection. Bypass the
            // per-channel store entirely and requery every channel so they
            // all switch together.
            sharedModTags = sess.modTags.slice();
            clearAndRefillAll();
            return;
        }
        channel.modTags = sess.modTags.slice();
        clearAndRefill(channel).then(() => commitCurrent(channel));
    }

    function requestAdvance(ws, sessionId) {
        const key = sessionKeyOf(ws, sessionId);
        const sess = sessionsByKey.get(key);
        if (!sess) return;
        const target = isMergeActive() ? mergeDriverChannel : sess.channel;
        markAlive(target);
        advance(target);
    }

    async function requestReshuffle(ws, sessionId) {
        const key = sessionKeyOf(ws, sessionId);
        const sess = sessionsByKey.get(key);
        if (!sess) return;
        if (reshuffle) {
            try { await reshuffle(); }
            catch (err) { console.warn(`[orchestrator] reshuffle failed: ${err.message}`); }
        }
        const target = isMergeActive() ? mergeDriverChannel : sess.channel;
        markAlive(target);
        await clearAndRefill(target);
        commitCurrent(target);
    }

    function notifyImageReady(ws, sessionId, id, durationMs) {
        const key = sessionKeyOf(ws, sessionId);
        const sess = sessionsByKey.get(key);
        if (!sess) { dbg(`imageReady dropped: no session for key=${key} id=${id}`); return; }
        const target = isMergeActive() ? mergeDriverChannel : sess.channel;
        if (target.phase !== 'loading') {
            dbg(`imageReady dropped: channel ${target.deviceId} phase=${target.phase} (not loading) key=${key} id=${id}`);
            return;
        }
        if (Number(id) !== Number(target.currentId)) {
            dbg(`imageReady dropped: id mismatch key=${key} reported=${id} currentId=${target.currentId} on ${target.deviceId}`);
            return;
        }
        if (!target.expectedReady.has(key)) {
            dbg(`imageReady dropped: key=${key} not in expectedReady={${Array.from(target.expectedReady).join(',')}} on ${target.deviceId}`);
            return;
        }
        // Track the longest clip length reported for this image so the dwell
        // (computed in promoteToDisplaying, which fires below on first-ready)
        // can extend to cover a video that outruns the interval. Ignored for
        // images, which don't send a duration.
        const dur = Number(durationMs);
        if (Number.isFinite(dur) && dur > 0) {
            target.currentDurationMs = Math.max(target.currentDurationMs || 0, dur);
        }
        target.ready.add(key);
        markAlive(target);
        // A present screen has confirmed it rendered this post — credit the
        // view exactly once per showing (dedup on lastCountedId; a recurring
        // id counts again as a genuine new view). This is the only place views
        // are counted, so posts no responding screen showed are never credited.
        if (target.currentId !== target.lastCountedId) {
            target.lastCountedId = target.currentId;
            if (incrementDisplayCount) incrementDisplayCount(target.currentId);
        }
        dbg(`imageReady accepted: key=${key} id=${id} on ${target.deviceId} ready=${target.ready.size}/${target.expectedReady.size}`);
        startTimerIfReady(target);
    }

    // Advance one post to a fresh frame when every display on the channel has
    // gone absent, then park — so the next arrival sees something new without
    // burning a broadcast, a display_count bump, or prefetch work no one will
    // see. The post is delivered when someone returns (notifyPresent → true
    // re-commits it through the normal load/dwell cycle) and counted only once
    // that returning screen confirms it rendered (notifyImageReady).
    // Bounded to a single advance, so a dark channel never cycles blind.
    async function darkAdvance(channel) {
        if (channel.phase === 'idle' || channel.currentId === null) return;
        if (channel.queue.length > 0) channel.queue.shift();
        await refillQueue(channel);
        const current = channel.queue[0] || null;
        channel.currentId = current ? current.id : null;
        channel.currentDurationMs = Number(current && current.durationMs) || 0;
        channel.dwellDeadline = null;
        stopDwellTimer(channel);
        stopReadyTimer(channel);
        // phase stays 'displaying'; parked (no timer, not broadcast).
    }

    function applyPresenceChange(channel, wasActive, signalPresent) {
        // A parked channel already handled its last session leaving in
        // removeSession(). Later device-level visibility bookkeeping must not
        // advance or recommit unattended channels. A merge driver's audience
        // is every merged session, so it is attended while any of them is
        // connected, with or without a session of its own.
        if (broadcastTargets(channel).length === 0) return;
        markAlive(channel);
        const active = channelActive(channel);
        if (channel.phase === 'loading') {
            channel.expectedReady = expectedReadersFor(channel);
            for (const key of Array.from(channel.ready)) {
                if (!channel.expectedReady.has(key)) channel.ready.delete(key);
            }
            if (channel.expectedReady.size === 0) promoteToDisplaying(channel);
            else startTimerIfReady(channel);
        } else if (channel.phase === 'displaying' && active !== wasActive) {
            if (active) {
                // Someone returned: deliver the parked fresh post through the
                // normal readiness/dwell path.
                commitCurrent(channel);
            } else {
                // Everyone left: one dark advance to a fresh post, then park.
                darkAdvance(channel).catch(() => {});
            }
        }
        if (signalPresent) schedulePrefetch(channel);
    }

    // Session-scoped renderer state. The session must already be registered so
    // the server can resolve the channel from (ws, sessionId).
    function notifyPresent(ws, sessionId, present) {
        const key = sessionKeyOf(ws, sessionId);
        const sess = sessionsByKey.get(key);
        if (!sess) return;
        const channel = isMergeActive() ? mergeDriverChannel : sess.channel;
        const wasActive = channelActive(channel);
        sessionPresence.set(key, !!present);
        applyPresenceChange(channel, wasActive, !!present);
    }

    // Compatibility/device fallback used by visibility-only or old clients.
    // Explicit per-session reports take precedence for their own sessions.
    function notifyDevicePresent(deviceId, present) {
        if (typeof deviceId !== 'string' || !deviceId) return;
        const affected = Array.from(channels.values()).filter((c) => c.deviceId === deviceId);
        const targets = isMergeActive()
            ? (affected.length > 0 ? [mergeDriverChannel] : [])
            : affected;
        const prior = new Map(targets.map((channel) => [channel, channelActive(channel)]));
        devicePresence.set(deviceId, !!present);
        for (const channel of new Set(targets)) {
            applyPresenceChange(channel, prior.get(channel), !!present);
        }
    }

    function setTagList(ws, sessionId, listNumber) {
        const key = sessionKeyOf(ws, sessionId);
        const sess = sessionsByKey.get(key);
        if (!sess) return;
        const channel = sess.channel;
        markAlive(channel);
        const n = Number(listNumber);
        if (!Number.isFinite(n) || n < 0) return;
        // While merged, only the driver channel's sessions can change the
        // active list. Audience channels are paused; honoring their request
        // would silently mutate state the driver doesn't know about.
        if (isMergeActive() && channel !== mergeDriverChannel) return;
        if (sharedTagsEnabled()) {
            // Shared mode: one global active list for every channel. The
            // per-channel currentTagsList is bypassed; update the shared
            // index and requery every channel so they all switch together.
            if (sharedTagsList === n) return;
            sharedTagsList = n;
            clearAndRefillAll();
            return;
        }
        if (channel.currentTagsList === n) return;
        channel.currentTagsList = n;
        clearAndRefill(channel).then(() => commitCurrent(channel));
    }

    function notifyBlockedChange() {
        const blockedIdSet = new Set((getBlockedIds() || []).map(Number));
        const blockedTagSet = expandBlockedTags(getBlockedTags() || []);
        for (const channel of channels.values()) {
            const before = channel.queue.length;
            channel.queue = channel.queue.filter((entry) => !blockedIdSet.has(Number(entry.id)));
            if (isMergeActive() && channel !== mergeDriverChannel) continue;
            const dropped = channel.queue.length !== before;
            if (dropped) {
                refillQueue(channel).then(() => commitCurrent(channel));
            } else {
                refillQueue(channel);
            }
        }
    }

    // Re-run every active channel's query against the current selection
    // inputs (e.g. after the ratio window changed in config). Mirrors the
    // setModTags/reshuffle path: clear, refill, re-commit so the new
    // constraint takes effect immediately. Parked channels are skipped —
    // they rebuild from the live getter on reconnect. While merged only the
    // driver channel runs, so only it is requeried.
    function requeryAll() {
        for (const channel of channels.values()) {
            if (channel.parked) continue;
            if (isMergeActive() && channel !== mergeDriverChannel) continue;
            clearAndRefill(channel).then(() => commitCurrent(channel));
        }
    }

    function claimDisplaySync(ws, sessionId, enabled) {
        const key = sessionKeyOf(ws, sessionId);
        const sess = sessionsByKey.get(key);
        if (!sess) return;
        const channel = sess.channel;
        markAlive(channel);
        if (enabled) {
            if (mergeDriverChannel === channel) return;
            mergeDriverChannel = channel;
            for (const c of channels.values()) {
                if (c === channel) continue;
                stopDwellTimer(c);
                stopReadyTimer(c);
                c.phase = 'idle';
                c.dwellDeadline = null;
            }
            channel.expectedReady = expectedReadersFor(channel);
            channel.ready = new Set();
            channel.phase = 'loading';
            broadcastPlayback(channel);
            if (channel.expectedReady.size === 0) promoteToDisplaying(channel);
            else armReadyTimer(channel);
        } else if (channel === mergeDriverChannel) {
            // Any session on the driver channel can release the merge.
            releaseMerge();
        }
    }

    function releaseMerge() {
        const wasDriver = mergeDriverChannel;
        mergeDriverChannel = null;
        if (!wasDriver) return;
        for (const channel of channels.values()) {
            if (channel === wasDriver) {
                channel.expectedReady = expectedReadersFor(channel);
                channel.ready = new Set();
                if (channel.currentId !== null) {
                    channel.phase = 'loading';
                    broadcastPlayback(channel);
                    if (channel.expectedReady.size === 0) promoteToDisplaying(channel);
                    else armReadyTimer(channel);
                } else {
                    channel.phase = 'idle';
                }
                continue;
            }
            if (channel.queue.length === 0) {
                refillQueue(channel).then(() => commitCurrent(channel));
            } else {
                commitCurrent(channel);
            }
        }
    }

    const idleRefillTimer = setInterval(() => {
        for (const channel of channels.values()) {
            if (channel.parked) continue;
            if (channel.phase !== 'idle') continue;
            if (channel.queue.length > 0) continue;
            if (channel.refilling) continue;
            if (isMergeActive() && channel !== mergeDriverChannel) continue;
            refillQueue(channel).then(() => {
                if (channel.queue.length > 0) commitCurrent(channel);
            });
        }
    }, IDLE_REFILL_INTERVAL_MS);
    if (typeof idleRefillTimer.unref === 'function') idleRefillTimer.unref();

    function close() {
        clearInterval(idleRefillTimer);
        for (const channel of channels.values()) {
            stopDwellTimer(channel);
            stopReadyTimer(channel);
            channel.sessions.clear();
            channel.queue.length = 0;
        }
        channels.clear();
        sessionsByKey.clear();
        sessionPresence.clear();
        devicePresence.clear();
        wsSessions.clear();
        mergeDriverChannel = null;
    }

    const testChannels = {
        get size() { return channels.size; },
        get(deviceId) {
            return channels.get(deviceId)
                || Array.from(channels.values()).find((channel) => channel.deviceId === deviceId);
        },
    };

    return {
        register,
        unregister,
        unregisterSession,
        setModTags,
        setTagList,
        requestAdvance,
        requestReshuffle,
        // The active tag-list index in shared-tag mode — the single global
        // selection every channel runs. Lets HTTP routes (e.g. /random)
        // default to whatever the displays are currently showing.
        getActiveTagsList: () => sharedTagsList,
        notifyImageReady,
        notifyPresent,
        notifyDevicePresent,
        notifyBlockedChange,
        requeryAll,
        claimDisplaySync,
        close,
        // exposed for tests
        _channels: testChannels,
        _state: () => ({
            mergeDriverDeviceId: mergeDriverChannel?.deviceId || null,
            channels: Array.from(channels.values()).map((c) => ({
                channelId: c.channelId,
                deviceId: c.deviceId,
                sessionId: c.sessionId,
                phase: c.phase,
                currentId: c.currentId,
                queue: c.queue.slice(),
                sessionCount: c.sessions.size,
                expectedReady: c.expectedReady.size,
                ready: c.ready.size,
                readyTimeoutStreak: c.readyTimeoutStreak,
                hasTimer: !!c.timer,
                dwellRemaining: c.dwellDeadline ? c.dwellDeadline - Date.now() : null,
                readyRemaining: c.readyDeadline ? c.readyDeadline - Date.now() : null,
            })),
        }),
        _channelFor: (deviceId, sessionId) => channels.get(channelKeyOf(deviceId, sessionId)),
    };
}

function clampInterval(v) {
    const n = Number(v);
    if (!Number.isFinite(n)) return 15000;
    return Math.max(2000, Math.min(3600000, n));
}
function numberOrNull(v) {
    const n = Number(v);
    return Number.isFinite(n) ? n : null;
}

module.exports = { createOrchestrator };
