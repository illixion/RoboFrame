'use strict';
//
// WebSocket broker + MQTT bridge — owns per-device state, the push-based
// tagLists/displayState protocol, and the MQTT bridge that exposes each
// kiosk to Home Assistant via discovery (no manual helper entities).
//
// Block lists are server-only state. The orchestrator filters blocked
// posts out of every channel's queue before broadcasting `playback`, so
// clients never see a `blocked` frame on the wire. `block { id }` from a
// client persists into data.json and triggers an orchestrator advance;
// hand-edits to data.json's blockedIds/blockedTags do the same.
//
// An optional read-side HA WebSocket subscription forwards picked sensor
// state changes back to kiosks via the `update` action — used by the kiosk
// frontend to show outdoor temperature, etc. That's the only thing the HA
// WebSocket path does now: control flows through MQTT.
//
// Hosted by imagemirror's main process; mounted via setupBroker(). Nothing
// here talks to the image API directly — they share a process and an Express
// app + http.Server.
//
const crypto = require('crypto');
const fs = require('fs');
const path = require('path');
const WebSocket = require('ws');
const { pickEnv, loadConfig } = require('@roboframe/shared');
const { createOrchestrator } = require('./orchestrator');
const { createMqttBridge } = require('./mqtt-bridge');
const { buildWeatherPayload, supportedForecasts } = require('./weather');

const AUDIO_ACTIONS = new Set(['playAudio', 'stopAudio']);

function setupBroker({ server, tlsServer, app, config, dataPath, search, reshuffle, incrementDisplayCount, imageCache, prefetcher, prefetchVariant, getAnimationDurationMs, expandBlockedTags }) {
    const srv = config.server || {};
    const ha = srv.ha || {};
    const mqttCfg = srv.mqtt || {};

    // ±window the orchestrator expands a client's raw aspect ratio into.
    // Live-reloadable: the config watcher below updates `ratioWindow` and
    // requeries active channels, so a roboframe.config.json edit takes effect
    // without a restart. env > config > default, re-evaluated on each reload.
    function readRatioWindow(cfg) {
        return pickEnv('SLIDESHOW_RATIO_WINDOW', cfg?.server?.slideshow?.ratioWindow, 0.15, { type: 'number' });
    }
    let ratioWindow = readRatioWindow(config);

    // When enabled, the active tag-list index and mod tags become a single
    // global selection shared by every channel regardless of deviceId — see
    // orchestrator's shared-tag mode. Distinct from displaySync (which merges
    // playback frames). Live-reloadable like ratioWindow.
    function readSharedTags(cfg) {
        return pickEnv('SLIDESHOW_SHARED_TAGS', cfg?.server?.slideshow?.sharedTags, false, { type: 'boolean' });
    }
    let sharedTags = readSharedTags(config);

    // Readiness-barrier fallback budget (ms). A client that stays on the
    // socket but stops sending `imageReady` — a frozen render loop, not a dead
    // socket — would otherwise park its channel on one frame indefinitely. If
    // no expected session reports within this budget the orchestrator promotes
    // the frame anyway and logs the laggards. 0 disables (park forever, the
    // old behaviour). Per-channel, so it keys on deviceId. Live-reloadable;
    // takes effect on the next loading phase, no requery needed.
    function readReadyTimeout(cfg) {
        return pickEnv('SLIDESHOW_READY_TIMEOUT_MS', cfg?.server?.slideshow?.readyTimeoutMs, 15000, { type: 'number' });
    }
    let readyTimeout = readReadyTimeout(config);

    const rpcToken = pickEnv('RPC_TOKEN', srv.rpcToken, '');
    const accessToken = pickEnv('ACCESS_TOKEN', config.accessToken, '');
    const HA_URL = pickEnv('HA_URL', ha.url, '');
    const HA_TOKEN = pickEnv('HA_TOKEN', ha.token, '');
    const HA_FILTER_ENTITIES = pickEnv('HA_FILTER_ENTITIES', ha.filterEntities, [], { type: 'csv' });
    // A `weather.*` entity to publish as the `weather` frame (conditions plus
    // hourly/daily forecasts). Empty disables the widget feed.
    const HA_WEATHER_ENTITY = pickEnv('HA_WEATHER_ENTITY', ha.weatherEntity, '');
    const WEATHER_FORECAST_REFRESH_MS = 15 * 60 * 1000;

    // HA WebSocket subscription is auto-enabled when both URL and token are
    // present and used only to forward sensor state changes (see HA_FILTER_ENTITIES)
    // to kiosks. Control flow uses MQTT (see mqtt-bridge.js).
    const HA_ENABLED = (ha.enabled !== false) && !!(HA_URL && HA_TOKEN);

    if (!rpcToken) {
        console.error('ERROR: rpcToken is required (set server.rpcToken in roboframe.config.json or RPC_TOKEN env var)');
        process.exit(1);
    }
    if (!accessToken) {
        console.error('ERROR: accessToken is required (set top-level accessToken in roboframe.config.json or ACCESS_TOKEN env var)');
        process.exit(1);
    }
    if (accessToken === rpcToken) {
        console.error('ERROR: accessToken must differ from rpcToken — they grant different privilege tiers');
        process.exit(1);
    }

    const wss = new WebSocket.Server({ noServer: true });
    const attachWsUpgrade = (srv) => {
        srv.on('upgrade', (req, socket, head) => {
            let pathname = '';
            try { pathname = new URL(req.url, 'ws://placeholder').pathname; } catch (_) {}
            if (pathname !== '/rpc/ws') { socket.destroy(); return; }
            wss.handleUpgrade(req, socket, head, (ws) => {
                wss.emit('connection', ws, req);
            });
        });
    };
    attachWsUpgrade(server);
    if (tlsServer) attachWsUpgrade(tlsServer);

    // ----- In-memory state -------------------------------------------------
    const displayStates = {};              // deviceId → last `displayState` message
    // deviceId → { sources: Map<ws, {visible, at}>, aggregate, lastChangedAt }
    // Visibility is OR-ed across every ws reporting for the same deviceId so
    // two reporters on one device (browser kiosk + visionOS viewer, or PIR
    // agent + foreground app) can't fight: as long as ANY of them reports
    // visible:true the device is treated as visible. Aggregate flips drive
    // both the orchestrator pause/resume and the HA motion publish.
    const visibilityStates = {};
    const haStates = {};                   // entity_id → last `update` message
    let weatherMessage = null;             // last `weather` frame, replayed like haStates
    const deviceWs = new Map();            // deviceId → ws (most recent kiosk for that ID)
    const wsDeviceIds = new WeakMap();     // ws → Set<deviceId> claimed by this ws
    const deviceRefcount = new Map();      // deviceId → count of live ws that have claimed it
    const removedLegacyDevices = new Set();

    // --- Liveness heartbeat ------------------------------------------------
    // visionOS (and any suspended client) can leave a socket half-open: the
    // TCP path lingers, `ws.on('close')` never fires, and the server keeps
    // treating the client as present — so it never dark-advances/parks and the
    // returning viewer sees a stale image. We proactively ping every client;
    // one that misses a full interval of pongs is terminated, which fires the
    // normal close path (presence/visibility drop → dark-advance + park; a
    // returning client then reconnects and gets the parked-fresh post replayed).
    const HEARTBEAT_INTERVAL_MS = 5000;    // ping cadence → dead sockets reaped in ~5-10s
    // --- Connected-sensor grace --------------------------------------------
    // `connected` (binary_sensor.roboframe_<id>_connected) means "a slideshow
    // client window exists for this deviceId" and drives suppress-wake
    // automations. A brief background/reconnect churn (or the heartbeat reaping
    // a suspended-then-resumed VP) must NOT blip it and flap a physical
    // display awake, so the OFF edge is deferred: when the last socket for a
    // deviceId drops we start a grace timer, cancelled if any socket reattaches
    // that deviceId before it fires. Freshness/motion are NOT graced — only
    // this connectivity signal.
    const CONNECTED_GRACE_MS = 45000;
    const connectedOffTimers = new Map();  // deviceId → pending publishConnected(false) timer

    function cancelConnectedOff(deviceId) {
        const t = connectedOffTimers.get(deviceId);
        if (t) { clearTimeout(t); connectedOffTimers.delete(deviceId); }
    }

    function scheduleConnectedOff(deviceId) {
        cancelConnectedOff(deviceId);
        const t = setTimeout(() => {
            connectedOffTimers.delete(deviceId);
            if (!(deviceRefcount.get(deviceId) > 0)) mqtt.publishConnected(deviceId, false);
        }, CONNECTED_GRACE_MS);
        if (typeof t.unref === 'function') t.unref();
        connectedOffTimers.set(deviceId, t);
    }

    // Track every (ws, deviceId) association in one place so the close handler
    // can announce a `displayDisconnect` for each deviceId this ws was the
    // most recent reporter for.
    // Recompute aggregate visibility for a deviceId from its per-ws sources.
    // Returns the new aggregate if it changed (so the caller can fan out to
    // orchestrator/MQTT/peers), or null when unchanged.
    function recomputeVisibility(deviceId) {
        const state = visibilityStates[deviceId];
        if (!state) return null;
        let agg = false;
        for (const v of state.sources.values()) {
            if (v.visible) { agg = true; break; }
        }
        if (agg === state.aggregate) return null;
        state.aggregate = agg;
        state.lastChangedAt = Date.now();
        return agg;
    }

    function attachDeviceId(ws, deviceId) {
        if (typeof deviceId !== 'string' || !deviceId) return;
        cancelConnectedOff(deviceId);
        let set = wsDeviceIds.get(ws);
        if (!set) { set = new Set(); wsDeviceIds.set(ws, set); }
        if (!set.has(deviceId)) {
            set.add(deviceId);
            const prev = deviceRefcount.get(deviceId) || 0;
            deviceRefcount.set(deviceId, prev + 1);
            if (prev === 0) mqtt.publishConnected(deviceId, true);
        }
        deviceWs.set(deviceId, ws);
    }
    // Local data store — a single hand-editable JSON file holding three
    // arrays. Reads always go through readDataStore() (no in-memory cache),
    // so a hand-edit between the broker's read-modify-write of any one
    // field can't be clobbered by a stale cache. SSD latency is fine; data
    // safety wins.
    //
    // The file is also watched: an external edit triggers a broadcast of
    // the affected slice. The watcher only fires the broadcast — the
    // actual reads happen on demand elsewhere.

    function parseTagListsField(raw) {
        if (!Array.isArray(raw)) return [];
        // Accept both array-of-arrays (canonical) and array-of-strings (each
        // string a space-separated list) — same forgiveness rule the
        // protocol applies on the wire.
        return raw.map((entry) => {
            if (Array.isArray(entry)) return entry.map(String);
            if (typeof entry === 'string') return entry.split(/\s+/).filter(Boolean);
            return [];
        });
    }

    function ensureDataFile() {
        if (!fs.existsSync(dataPath)) {
            fs.mkdirSync(path.dirname(dataPath), { recursive: true });
            fs.writeFileSync(dataPath, JSON.stringify({
                blockedIds: [],
                blockedTags: [],
                tagLists: [],
            }, null, 2) + '\n');
        }
    }

    function readDataStore() {
        try {
            const raw = JSON.parse(fs.readFileSync(dataPath, 'utf-8'));
            return {
                blockedIds: Array.isArray(raw.blockedIds) ? raw.blockedIds : [],
                blockedTags: Array.isArray(raw.blockedTags)
                    ? raw.blockedTags.map(String).filter(Boolean)
                    : [],
                tagLists: parseTagListsField(raw.tagLists),
            };
        } catch (err) {
            console.warn(`Failed to read ${dataPath}: ${err.message}; treating as empty`);
            return { blockedIds: [], blockedTags: [], tagLists: [] };
        }
    }

    /// Read-modify-write: pulls the latest values from disk before applying
    /// the partial update, so we can never overwrite an external edit to a
    /// field we weren't even touching.
    function writeDataStore(updates) {
        const current = readDataStore();
        const merged = {
            blockedIds: updates.blockedIds ?? current.blockedIds,
            blockedTags: updates.blockedTags ?? current.blockedTags,
            tagLists: updates.tagLists ?? current.tagLists,
        };
        fs.writeFileSync(dataPath, JSON.stringify(merged, null, 2) + '\n');
        return merged;
    }

    // ----- Device telemetry (reportMetrics / reportLog) --------------------
    // Append-only JSONL sink for client device telemetry, emitted by
    // web frontend JS and Spatialshash slideshows. Kept separate from
    // data.json — that file is hand-editable config; this is high-volume
    // machine output. Rotated at ~5 MB to a single .1 backup so it can't
    // grow unbounded. See docs/protocol.md `reportMetrics` / `reportLog`.
    const telemetryPath = path.join(path.dirname(dataPath), 'telemetry.jsonl');
    const TELEMETRY_MAX_BYTES = 5 * 1024 * 1024;
    function appendTelemetry(kind, payload) {
        try {
            const line = JSON.stringify({ kind, recvTs: Date.now(), ...payload }) + '\n';
            try {
                const st = fs.statSync(telemetryPath);
                if (st.size + Buffer.byteLength(line) > TELEMETRY_MAX_BYTES) {
                    fs.renameSync(telemetryPath, telemetryPath + '.1');
                }
            } catch { /* not created yet — first write makes it */ }
            fs.appendFileSync(telemetryPath, line);
        } catch (err) {
            console.warn(`Failed to append telemetry: ${err.message}`);
        }
    }

    ensureDataFile();
    // Snapshot used by the file watcher to dedupe broadcasts. Updated when
    // the broker writes its own changes (see saveBlockedIds) so the watcher
    // doesn't re-broadcast our own writes.
    let lastBroadcastSnapshot = (() => {
        const init = readDataStore();
        return {
            blockedIds: JSON.stringify(init.blockedIds),
            blockedTags: JSON.stringify(init.blockedTags),
            tagLists: JSON.stringify(init.tagLists),
        };
    })();

    function getBlockedTags() { return readDataStore().blockedTags; }
    function getBlockedPosts() { return readDataStore().blockedIds; }
    function getTagLists() { return readDataStore().tagLists; }
    function saveBlockedIds(updated) {
        writeDataStore({ blockedIds: updated });
        lastBroadcastSnapshot.blockedIds = JSON.stringify(updated);
    }

    // Add an id to the server-only blocklist. Persists it, evicts any cached
    // variant, and kicks the orchestrator to drop it from every channel's
    // queue. Shared by the WS `block` action and the HTTP /block route.
    // Returns true if the id was newly blocked, false if already present.
    function blockPostId(id) {
        if (!id) return false;
        const blocked = getBlockedPosts();
        if (blocked.includes(id)) return false;
        blocked.push(id);
        saveBlockedIds(blocked);
        console.log(`Blocked post ID: ${id}`);
        if (imageCache) imageCache.evictPost(id);
        if (orchestrator) orchestrator.notifyBlockedChange();
        return true;
    }

    // ----- File watcher: detect external edits, broadcast diffs ------------
    let dataReloadTimer = null;
    let dataWatcher = null;
    try {
        dataWatcher = fs.watch(dataPath, () => {
            if (dataReloadTimer) clearTimeout(dataReloadTimer);
            dataReloadTimer = setTimeout(() => {
                const current = readDataStore();
                const tagListsKey = JSON.stringify(current.tagLists);
                const blockedKey = JSON.stringify(current.blockedIds);
                const blockedTagsKey = JSON.stringify(current.blockedTags);

                if (tagListsKey !== lastBroadcastSnapshot.tagLists) {
                    console.log(`${dataPath} changed; broadcasting tagLists`);
                    broadcast({ action: 'tagLists', payload: current.tagLists });
                    lastBroadcastSnapshot.tagLists = tagListsKey;
                }
                if (blockedKey !== lastBroadcastSnapshot.blockedIds
                    || blockedTagsKey !== lastBroadcastSnapshot.blockedTags) {
                    // Block lists are server-only — no client frame is
                    // emitted. Just kick the orchestrator to drop newly
                    // blocked posts from every channel's queue.
                    console.log(`${dataPath} changed; applying blocklist update`);
                    lastBroadcastSnapshot.blockedIds = blockedKey;
                    lastBroadcastSnapshot.blockedTags = blockedTagsKey;
                    if (imageCache) {
                        for (const id of current.blockedIds) imageCache.evictPost(id);
                    }
                    if (orchestrator) orchestrator.notifyBlockedChange();
                }
            }, 50);
        });
    } catch (err) {
        console.warn(`Could not watch ${dataPath}: ${err.message}`);
    }

    // ----- Broadcast utility -----------------------------------------------
    function broadcast(message, except = null) {
        const data = JSON.stringify(message);
        // Cache select message types so late joiners get the current state.
        if (message.action === 'displayState' && message.payload?.target) {
            displayStates[message.payload.target] = message;
        }
        if (message.action === 'update' && message.payload?.entity) {
            haStates[message.payload.entity] = message;
        }
        if (message.action === 'weather') weatherMessage = message;
        // Sound is addressed: a targeted audio frame reaches only the sockets
        // of that device, so an announcement meant for one display doesn't
        // play in every browser and headset window too.
        const audioTarget = AUDIO_ACTIONS.has(message.action) ? message.payload?.target : null;
        wss.clients.forEach((client) => {
            if (client.readyState !== WebSocket.OPEN || client === except) return;
            if (audioTarget && !wsDeviceIds.get(client)?.has(audioTarget)) return;
            client.send(data);
        });
    }

    async function ensureClientConnected() {
        for (let i = 0; i < 30 && wss.clients.size === 0; i++) {
            await new Promise((r) => setTimeout(r, 1000));
        }
    }

    // ----- Slideshow orchestrator ------------------------------------------
    // The orchestrator is the single source of truth for "what's playing now".
    // It uses the broker's `broadcast` to push `playback` frames and reads tag
    // list state through the closures below.
    const orchestrator = search ? createOrchestrator({
        search,
        // Default seed for a new channel's currentTagsList. The active index
        // lives on each channel — see orchestrator.setTagList — so this is
        // only consulted when a channel is first created.
        getCurrentTagsList: () => 0,
        getTagLists,
        getBlockedIds: getBlockedPosts,
        getBlockedTags,
        ...(expandBlockedTags ? { expandBlockedTags } : {}),
        reshuffle,
        incrementDisplayCount,
        prefetcher,
        imageCache,
        prefetchVariant,
        getAnimationDurationMs,
        getRatioWindow: () => ratioWindow,
        getSharedTags: () => sharedTags,
        getReadyTimeout: () => readyTimeout,
    }) : null;

    // ----- Config watcher: hot-reload tunables -----------------------------
    // Re-read roboframe.config.json on change and apply the slideshow
    // tunables that are safe to swap live (ratioWindow, sharedTags,
    // readyTimeoutMs); structural settings (tokens, ports, paths) still
    // require a restart.
    let configReloadTimer = null;
    const configPath = config.configPath;
    if (configPath) {
        try {
            fs.watch(configPath, () => {
                if (configReloadTimer) clearTimeout(configReloadTimer);
                configReloadTimer = setTimeout(() => {
                    let fresh;
                    try { fresh = loadConfig({ reload: true }); }
                    catch (err) { console.warn(`Reload of ${configPath} failed: ${err.message}`); return; }
                    const next = readRatioWindow(fresh);
                    const nextShared = readSharedTags(fresh);
                    let requery = false;
                    if (next !== ratioWindow) {
                        console.log(`${configPath} changed; ratioWindow ${ratioWindow} -> ${next}`);
                        ratioWindow = next;
                        requery = true;
                    }
                    if (nextShared !== sharedTags) {
                        console.log(`${configPath} changed; sharedTags ${sharedTags} -> ${nextShared}`);
                        sharedTags = nextShared;
                        requery = true;
                    }
                    // readyTimeout is read live by the orchestrator on each
                    // loading phase — no requery, just swap the value.
                    const nextReady = readReadyTimeout(fresh);
                    if (nextReady !== readyTimeout) {
                        console.log(`${configPath} changed; readyTimeoutMs ${readyTimeout} -> ${nextReady}`);
                        readyTimeout = nextReady;
                    }
                    if (requery && orchestrator) orchestrator.requeryAll();
                }, 50);
            });
        } catch (err) {
            console.warn(`Could not watch ${configPath}: ${err.message}`);
        }
    }

    // ----- MQTT bridge -----------------------------------------------------
    // Auto-discovery for HA. When mqtt.url is empty in config the bridge is
    // disabled and every method below is a no-op, so the rest of the broker
    // doesn't need to feature-detect.
    const mqtt = createMqttBridge({
        config: mqttCfg,
        broadcast,
    });

    // ----- WebSocket connection handler ------------------------------------
    wss.on('connection', (ws, req) => {
        const clientId = req.headers['x-forwarded-for']?.split(',')[0].trim() || req.socket.remoteAddress;

        // Token-tiered auth on connect. `rpcToken` grants the `rpc` tier
        // (can call `rpcsend` to broadcast arbitrary actions). `accessToken`
        // grants the `access` tier (subscribe + kiosk-scoped actions only).
        // Prefer the `X-RoboFrame-Token` header so tokens never leak into URLs
        // or access logs; fall back to `?token=` for backwards compatibility.
        let connToken = (req.headers['x-roboframe-token'] || '').toString();
        if (!connToken) {
            try {
                const u = new URL(req.url, 'ws://placeholder');
                connToken = u.searchParams.get('token') || '';
            } catch (_) { /* leave empty */ }
        }
        const safeEq = (a, b) => {
            if (!a || !b) return false;
            const ba = Buffer.from(a);
            const bb = Buffer.from(b);
            return ba.length === bb.length && crypto.timingSafeEqual(ba, bb);
        };
        let tier = null;
        if (safeEq(connToken, rpcToken)) tier = 'rpc';
        else if (safeEq(connToken, accessToken)) tier = 'access';
        if (!tier) {
            console.warn(`Rejecting WebSocket client ${clientId}: missing or invalid token`);
            try { ws.close(1008, 'invalid token'); } catch (_) { /* ignore */ }
            return;
        }
        ws.tier = tier;
        console.log(`WebSocket client connected: ${clientId} (tier=${tier})`);

        // Liveness: a healthy client auto-answers protocol pings with a pong
        // (URLSession / browser WebSocket both do this at the framework level,
        // even while the app is idle). A suspended client cannot, so it fails
        // the heartbeat and gets reaped. Any inbound frame also proves life.
        ws.isAlive = true;
        ws.on('pong', () => { ws.isAlive = true; });

        ws.send(JSON.stringify({ action: 'tagLists', payload: getTagLists() }));
        // currentTagList is per-channel now and arrives in each `playback`
        // frame's `currentList` field. There's no global to send on connect.

        // Replay cached displayStates and HA sensor updates after a brief
        // settle window so a freshly connected (or reconnecting) client has
        // current panel state and the most recent sensor readings without
        // having to wait for the next HA state_changed event.
        setTimeout(() => {
            for (const target in displayStates) {
                ws.send(JSON.stringify(displayStates[target]));
            }
            for (const entity in haStates) {
                ws.send(JSON.stringify(haStates[entity]));
            }
            if (weatherMessage) ws.send(JSON.stringify(weatherMessage));
        }, 2000);

        ws.on('close', () => {
            console.log(`WebSocket client disconnected: ${clientId}`);
            if (orchestrator) orchestrator.unregister(ws);
            const claimed = wsDeviceIds.get(ws);
            if (claimed) {
                wsDeviceIds.delete(ws);
                // Drop this ws's visibility contribution before announcing
                // departure so the HA motion aggregate reflects only
                // still-connected reporters.
                for (const deviceId of claimed) {
                    const vstate = visibilityStates[deviceId];
                    if (vstate && vstate.sources.has(ws)) {
                        vstate.sources.delete(ws);
                        const aggregate = recomputeVisibility(deviceId);
                        if (aggregate !== null) {
                            mqtt.publishMotion(deviceId, aggregate);
                            if (orchestrator) orchestrator.notifyDevicePresent(deviceId, aggregate);
                        }
                    }
                }
                for (const deviceId of claimed) {
                    const prev = deviceRefcount.get(deviceId) || 0;
                    // Grace the OFF edge so a reconnect (or heartbeat-reaped
                    // VP that resumes) within the window doesn't flap a
                    // physical display awake. Presence/visibility above are
                    // NOT graced — freshness and motion stay prompt.
                    if (prev <= 1) {
                        deviceRefcount.delete(deviceId);
                        scheduleConnectedOff(deviceId);
                    } else {
                        deviceRefcount.set(deviceId, prev - 1);
                    }
                }
                for (const deviceId of claimed) {
                    // Only announce departure if this ws was still the most
                    // recent reporter for that deviceId — otherwise a newer
                    // session has already taken over and the peer's view of
                    // "still present" is correct.
                    if (deviceWs.get(deviceId) !== ws) continue;
                    deviceWs.delete(deviceId);
                    // Cached displayState / visibility is intentionally kept
                    // so that when a client for this deviceId (re)connects,
                    // the connect-time replay restores the last known panel
                    // state — including states that arrived (e.g. via HA or
                    // `rpcsend`) while no client was connected.
                    broadcast({
                        action: 'displayDisconnect',
                        payload: { target: deviceId },
                    });
                }
            }
        });

        ws.on('message', (message) => {
            ws.isAlive = true;   // any inbound frame proves the socket is live
            if (Buffer.byteLength(message) > 1024 * 1024) {
                console.warn(`Received message exceeds 1MB limit from ${clientId}`);
                ws.send(JSON.stringify({ error: 'Message too large' }));
                return;
            }
            let parsed;
            try { parsed = JSON.parse(message); }
            catch (err) { console.warn(`Malformed JSON from ${clientId}: ${err.message}`); return; }
            const { action, payload, token, sessionId } = parsed;
            // sessionId is the per-session multiplexing key. Required for
            // every action that the orchestrator routes through a session
            // (slideshowConfig, setModTags, setTagList, requestNext,
            // reshuffle, imageReady, displaySync, present). Connection-wide
            // actions (block, visibility, getDisplayState, ping, the various
            // report* frames, rpcsend) ignore it.
            function requireSessionId(label) {
                if (typeof sessionId !== 'string' || !sessionId) {
                    console.warn(`Missing sessionId on ${label} from ${clientId}; ignoring`);
                    return false;
                }
                return true;
            }

            if (action === 'block') {
                // Blocklist is server-only state. We persist the new id and
                // let the orchestrator drop it from every channel's queue;
                // clients see the effect via the resulting `playback`
                // advance, not via a `blocked` frame.
                blockPostId(payload?.id);

            } else if (action === 'getDisplayState' && payload?.target) {
                // Echo only the cached panel `displayState` (it carries
                // `state`, including a PIR/HA-driven `off`). Page-visibility is
                // a separate concept tracked via the `visibility` action;
                // folding `visible`/`visibilitySince` into a displayState frame
                // produced a `state`-less message that clients read as
                // `off=false` and used to re-enable a panel PIR had turned off.
                const lastMessage = displayStates[payload.target];
                if (lastMessage) {
                    ws.send(JSON.stringify(lastMessage));
                }
                for (const entityId in haStates) {
                    ws.send(JSON.stringify(haStates[entityId]));
                }
                if (weatherMessage) ws.send(JSON.stringify(weatherMessage));

            } else if (action === 'visibility') {
                // Home-location telemetry ONLY — drives the HA motion sensor.
                // It no longer pauses the slideshow or toggles displayState:
                // those are `present`'s job now (see the `present` action).
                // The one exception is back-compat: a deviceId that has never
                // reported `present` still has its channel driven by visibility.
                const deviceId = payload?.deviceId;
                const visible = payload?.visible;
                if (typeof deviceId !== 'string' || typeof visible !== 'boolean') {
                    console.warn('Invalid visibility payload:', payload);
                    return;
                }
                attachDeviceId(ws, deviceId);
                let state = visibilityStates[deviceId];
                if (!state) {
                    state = { sources: new Map(), aggregate: false, lastChangedAt: 0 };
                    visibilityStates[deviceId] = state;
                }
                state.sources.set(ws, { visible, at: Date.now() });
                const aggregate = recomputeVisibility(deviceId);
                if (aggregate !== null) {
                    mqtt.publishMotion(deviceId, aggregate);
                    if (orchestrator) orchestrator.notifyDevicePresent(deviceId, aggregate);
                }

            } else if (action === 'present') {
                // Slideshow-control signal for one logical session. The
                // orchestrator resolves its channel from (ws, sessionId).
                const deviceId = payload?.deviceId;
                const present = payload?.present;
                if (typeof deviceId !== 'string' || typeof present !== 'boolean') {
                    console.warn('Invalid present payload:', payload);
                    return;
                }
                attachDeviceId(ws, deviceId);
                if (orchestrator) {
                    if (typeof sessionId === 'string' && sessionId) {
                        orchestrator.notifyPresent(ws, sessionId, present);
                    } else {
                        // Back-compat for old single-session clients.
                        orchestrator.notifyDevicePresent(deviceId, present);
                    }
                }

            } else if (action === 'reportDisplay') {
                // Kiosk → broker: "I'm now in this state". Forward to MQTT
                // so HA's light entity reflects the local change, and
                // rebroadcast as a `displayState` so peer clients sharing
                // this deviceId converge on what the panel is actually
                // doing — without this, a PIR-driven wake on node-display
                // leaves an already-connected browser kiosk on the same
                // deviceId stuck on the prior `off` state.
                const deviceId = payload?.deviceId;
                if (typeof deviceId === 'string') {
                    attachDeviceId(ws, deviceId);
                    mqtt.publishLight(deviceId, {
                        state: payload.state,
                        brightness: payload.brightness,
                    });
                    if (typeof payload.state === 'string' || typeof payload.state === 'boolean') {
                        const onOff = (typeof payload.state === 'boolean')
                            ? (payload.state ? 'on' : 'off')
                            : (String(payload.state).toLowerCase() === 'off' ? 'off' : 'on');
                        broadcast({
                            action: 'displayState',
                            payload: { target: deviceId, state: onOff },
                        }, ws);
                    }
                }

            } else if (action === 'reportSensor') {
                // Kiosk → broker: arbitrary sensor reading (currently `als`).
                const deviceId = payload?.deviceId;
                const sensor = payload?.sensor;
                const value = payload?.value;
                if (typeof deviceId === 'string' && typeof sensor === 'string') {
                    attachDeviceId(ws, deviceId);
                    mqtt.publishSensor(deviceId, sensor, value);
                }

            } else if (action === 'reportSuppress') {
                // Kiosk → broker: "my wake-suppressor is now on/off". Mirror
                // to a HA switch entity via MQTT so the user can toggle it.
                const deviceId = payload?.deviceId;
                if (typeof deviceId === 'string') {
                    attachDeviceId(ws, deviceId);
                    mqtt.publishSuppress(deviceId, payload.state);
                }

            } else if (action === 'reportWebcam') {
                // Kiosk → broker: native webcam stream is on/off. Mirror to
                // a HA switch entity via MQTT.
                const deviceId = payload?.deviceId;
                if (typeof deviceId === 'string') {
                    attachDeviceId(ws, deviceId);
                    mqtt.publishWebcam(deviceId, { state: payload.state });
                }

            } else if (action === 'reportMetrics') {
                // Device → broker: periodic process-wide memory/state sample
                // (web kiosk JS errors or Hypnos). Appended to telemetry.jsonl
                // for diagnosing multi-window slideshow memory pressure during
                // live playback. Not part of the slideshow loop.
                const deviceId = payload?.deviceId;
                if (typeof deviceId === 'string') {
                    attachDeviceId(ws, deviceId);
                    appendTelemetry('metrics', payload);
                }

            } else if (action === 'reportLog') {
                // Device → broker: event-driven diagnostic log line (memory
                // warnings, working-set trims, oversized-decode guard hits).
                // Paired with reportMetrics; appended to telemetry.jsonl and
                // echoed to stdout so it shows up alongside server logs.
                const deviceId = payload?.deviceId;
                if (typeof deviceId === 'string') {
                    attachDeviceId(ws, deviceId);
                    appendTelemetry('log', payload);
                    const lvl = String(payload?.level || 'info');
                    console.log(`[device ${deviceId}] ${lvl}: ${payload?.message || ''}`);
                }

            } else if (action === 'slideshowConfig') {
                if (!requireSessionId('slideshowConfig')) return;
                if (orchestrator) orchestrator.register(ws, sessionId, payload || {});
                const deviceId = payload?.deviceId;
                attachDeviceId(ws, deviceId);
                // Hypnos briefly encoded its persistent window UUID as a
                // deviceId suffix. The corrected protocol uses that UUID as the
                // sessionId, so the server can remove the retained HA discovery
                // entries from that old format without a client-only mapping.
                if (typeof deviceId === 'string'
                    && /^[0-9a-f]{8}-[0-9a-f]{4}-[1-5][0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/i.test(sessionId)) {
                    const legacyDeviceId = `${deviceId}-${sessionId.toLowerCase()}`;
                    if (!removedLegacyDevices.has(legacyDeviceId)) {
                        removedLegacyDevices.add(legacyDeviceId);
                        mqtt.removeDevice(legacyDeviceId);
                    }
                }

            } else if (action === 'sessionEnd') {
                // Optional teardown for one logical session without closing
                // the underlying ws. Useful when a multiplexing client
                // closes one of N viewer windows but keeps others open.
                if (!requireSessionId('sessionEnd')) return;
                if (orchestrator) orchestrator.unregisterSession(ws, sessionId);

            } else if (action === 'setModTags') {
                if (!requireSessionId('setModTags')) return;
                if (orchestrator) orchestrator.setModTags(ws, sessionId, payload?.tags);

            } else if (action === 'requestNext') {
                if (!requireSessionId('requestNext')) return;
                if (orchestrator) orchestrator.requestAdvance(ws, sessionId);

            } else if (action === 'reshuffle') {
                if (!requireSessionId('reshuffle')) return;
                if (orchestrator) orchestrator.requestReshuffle(ws, sessionId);

            } else if (action === 'imageReady') {
                if (!requireSessionId('imageReady')) return;
                if (orchestrator && payload?.id != null) {
                    orchestrator.notifyImageReady(ws, sessionId, payload.id, payload.durationMs);
                }

            } else if (action === 'setTagList') {
                // Per-channel: only the sender's channel switches list.
                if (!requireSessionId('setTagList')) return;
                if (typeof payload?.listNumber === 'number' && orchestrator) {
                    orchestrator.setTagList(ws, sessionId, payload.listNumber);
                }

            } else if (action === 'ping') {
                ws.send(JSON.stringify({ action: 'pong' }));

            } else if (action === 'displaySync') {
                // displaySync merges every channel into one for the duration
                // of the claim. `enabled: true` makes the sender's channel
                // the merge driver (every other display mirrors that
                // channel); `enabled: false` releases the merge.
                if (!requireSessionId('displaySync')) return;
                if (typeof payload?.enabled === 'boolean' && orchestrator) {
                    orchestrator.claimDisplaySync(ws, sessionId, payload.enabled);
                }

            } else if (action === 'rpcsend') {
                if (ws.tier !== 'rpc' || token !== rpcToken) {
                    console.warn('Failed auth attempt from client:', clientId);
                    return;
                }
                const { action: nestedAction, payload: nestedPayload } = payload || {};
                if (nestedAction && nestedPayload) {
                    broadcast({ action: nestedAction, payload: nestedPayload });
                } else {
                    console.warn('Invalid payload for rpcsend action:', payload);
                }

            } else {
                console.warn(`Unknown action from WebSocket client: ${action}`);
            }
        });
    });

    // ----- HTTP routes (mounted on the host's Express app) ------------------
    app.get('/rpc/tags.json', (req, res) => {
        res.json(getTagLists());
    });

    // Block a post from HTTP — the kiosk-tier counterpart to the WS `block`
    // action, used by the /history page's Block button. Accepts either token
    // tier (same as the WS action, which is allowed on the access tier).
    app.get('/block', (req, res) => {
        const token = req.query.token || req.headers['x-roboframe-token'] || '';
        if (token !== accessToken && token !== rpcToken) {
            return res.status(401).send('Unauthorized: invalid or missing token');
        }
        const id = Number(req.query.id) || 0;
        if (!id) return res.status(400).send('Missing post ID');
        blockPostId(id);
        return res.status(200).send('Post blocked');
    });

    app.get('/rpc/send', async (req, res) => {
        const { action, payload, token } = req.query;
        if (token !== rpcToken) {
            console.warn('Failed auth attempt');
            return res.status(401).send('Unauthorized: Invalid token');
        }
        let parsedPayload = payload;
        try { parsedPayload = JSON.parse(payload); }
        catch (err) { console.warn('Failed to parse payload as JSON:', err.message); }
        console.log('[RPC message] Received:', { action, payload: parsedPayload });
        await ensureClientConnected();
        broadcast({ action, payload: parsedPayload });
        res.send('Message sent to WebSocket clients');
    });

    app.post('/rpc/deviceDC', require('express').text({ type: '*/*' }), async (req, res) => {
        let target;
        try {
            if (typeof req.body === 'string' && req.body.length) {
                const parsed = JSON.parse(req.body);
                target = parsed?.target;
            } else if (req.body && typeof req.body === 'object') {
                target = req.body.target || req.body?.payload?.target;
            }
        } catch (err) {
            console.warn('Failed to parse /rpc/deviceDC body as JSON:', err.message);
        }
        if (!target && req.query?.target) target = req.query.target;
        console.log(`[Device Disconnect] Display disconnected: ${target}`);
        await ensureClientConnected();
        broadcast({ action: 'displaySync', payload: { target, enabled: false } });
        res.status(204).send();
    });

    // ----- HA WebSocket sensor forwarder (read-only) ------------------------
    // Subscribes to state_changed events and forwards readings for the
    // entities listed in HA_FILTER_ENTITIES to kiosks via the `update`
    // action so they can render outdoor temperature, humidity, etc. All
    // control flow goes through the MQTT bridge above; this path never
    // calls services and never echoes anything back to HA.
    //
    // Liveness: a network blip (NAT rebind, tailscale hiccup, sleep/wake)
    // can leave this socket ESTABLISHED at the TCP level with nothing ever
    // arriving again — `close`/`error` never fire on a half-open connection,
    // so relying on those alone wedges every kiosk on a stale snapshot
    // forever (confirmed live 2026-09-24: this socket sat at 0 bytes for
    // 35+ minutes with zero reconnect attempts, while the MQTT bridge below
    // self-healed via its own keepalive the whole time). Same fix as
    // RAVEWebSocketTransport (SpatialHome/Hypnos): send an app-level HA
    // ping on an interval and force a reconnect if no frame at all — pong
    // or otherwise — has arrived by the time the timeout elapses. A stale
    // `readyState === OPEN` can't be trusted to tell a dead connection from
    // a live one, so the recovery is an unconditional teardown, not a retry.
    let haSocket = null;
    let haMessageId = 1;
    let haGetStatesId = 0;
    let haLastReceiveAt = 0;
    let haReconnectAttempt = 0;
    let haReconnectTimer = null;
    let haHeartbeatTimer = null;
    let haDisabled = false; // set on auth_invalid — a bad token won't fix itself on retry

    // Weather widget: the entity's last state plus forecasts fetched through
    // HA's response-bearing `weather.get_forecasts` action.
    const haPending = new Map();            // command id → { resolve, timer }
    let weatherState = null;
    let weatherForecasts = {};
    let weatherForecastAt = null;
    let weatherTimer = null;

    function publishWeather() {
        if (!HA_WEATHER_ENTITY) return;
        broadcast({
            action: 'weather',
            payload: buildWeatherPayload(HA_WEATHER_ENTITY, weatherState, weatherForecasts, weatherForecastAt),
        });
    }

    function haCommand(socket, command, timeoutMs = 20000) {
        return new Promise((resolve, reject) => {
            if (socket.readyState !== WebSocket.OPEN) return reject(new Error('HA socket closed'));
            const id = haMessageId++;
            const timer = setTimeout(() => { haPending.delete(id); reject(new Error('HA command timed out')); }, timeoutMs);
            haPending.set(id, { resolve, reject, timer });
            socket.send(JSON.stringify({ id, ...command }));
        });
    }

    async function refreshWeatherForecasts() {
        const socket = haSocket;
        if (!HA_WEATHER_ENTITY || !weatherState || !socket || socket.readyState !== WebSocket.OPEN) return;
        const next = {};
        for (const kind of supportedForecasts(weatherState.attributes)) {
            try {
                const result = await haCommand(socket, {
                    type: 'call_service', domain: 'weather', service: 'get_forecasts',
                    target: { entity_id: HA_WEATHER_ENTITY },
                    service_data: { type: kind }, return_response: true,
                });
                const rows = result?.response?.[HA_WEATHER_ENTITY]?.forecast;
                if (Array.isArray(rows)) next[kind] = rows;
            } catch (err) {
                console.warn(`[weather] ${kind} forecast request failed: ${err.message}`);
            }
        }
        // Keep the previous rows for a kind that failed; an empty fetch is
        // not worth wiping a good forecast for.
        if (Object.keys(next).length) {
            weatherForecasts = { ...weatherForecasts, ...next };
            weatherForecastAt = new Date().toISOString();
        }
        publishWeather();
    }

    const HA_PING_INTERVAL_MS = 25000;
    const HA_PONG_TIMEOUT_MS = 10000;
    const HA_RECONNECT_MIN_MS = 2000;
    const HA_RECONNECT_MAX_MS = 30000;

    function scheduleHaReconnect() {
        if (haDisabled || haReconnectTimer) return;
        const delay = Math.min(HA_RECONNECT_MAX_MS, HA_RECONNECT_MIN_MS * Math.pow(2, haReconnectAttempt++));
        console.log(`Disconnected from Home Assistant, reconnecting in ${Math.round(delay / 1000)}s...`);
        haReconnectTimer = setTimeout(() => { haReconnectTimer = null; connectToHA(); }, delay);
        if (typeof haReconnectTimer.unref === 'function') haReconnectTimer.unref();
    }

    function connectToHA() {
        haSocket = new WebSocket(HA_URL);
        haSocket.on('open', () => {
            console.log('Connected to Home Assistant WebSocket API (sensor forwarding)');
            haSocket.send(JSON.stringify({ type: 'auth', access_token: HA_TOKEN }));
        });
        haSocket.on('message', (data) => {
            haLastReceiveAt = Date.now();
            const message = JSON.parse(data);
            if (message.type === 'auth_invalid') {
                console.error('HA authentication failed:', message.message, '— disabling HA sensor forwarding');
                haDisabled = true;
                haSocket.close();
                return;
            }
            if (message.type === 'auth_ok') {
                haReconnectAttempt = 0; // real traffic proves the connection; reset backoff
                // Subscribe to future changes, then prime the cache with a
                // one-shot get_states so reconnecting clients see current
                // readings even if no state_changed event fired since the
                // broker started.
                haSocket.send(JSON.stringify({ id: haMessageId++, type: 'subscribe_events', event_type: 'state_changed' }));
                haGetStatesId = haMessageId++;
                haSocket.send(JSON.stringify({ id: haGetStatesId, type: 'get_states' }));
                return;
            }
            if (message.type === 'result' && haPending.has(message.id)) {
                const pending = haPending.get(message.id);
                haPending.delete(message.id);
                clearTimeout(pending.timer);
                if (message.success) pending.resolve(message.result);
                else pending.reject(new Error(message.error?.message || 'HA command failed'));
                return;
            }
            if (message.type === 'result' && message.id === haGetStatesId && Array.isArray(message.result)) {
                const weather = HA_WEATHER_ENTITY && message.result.find((s) => s?.entity_id === HA_WEATHER_ENTITY);
                if (weather) {
                    weatherState = weather;
                    publishWeather();
                    refreshWeatherForecasts();
                }
                for (const s of message.result) {
                    if (!s?.entity_id) continue;
                    if (HA_FILTER_ENTITIES.length === 0 || !HA_FILTER_ENTITIES.includes(s.entity_id)) continue;
                    broadcast({
                        action: 'update',
                        payload: {
                            entity: s.entity_id,
                            state: s.state,
                            attributes: s.attributes,
                        },
                    });
                }
                return;
            }
            if (message.type === 'event' && message.event?.data?.entity_id) {
                const { entity_id, new_state } = message.event.data;
                if (!new_state) return;
                if (entity_id === HA_WEATHER_ENTITY) {
                    const hadForecastKinds = supportedForecasts(weatherState?.attributes).length;
                    weatherState = new_state;
                    publishWeather();
                    if (!hadForecastKinds) refreshWeatherForecasts();
                }
                if (HA_FILTER_ENTITIES.length === 0 || !HA_FILTER_ENTITIES.includes(entity_id)) return;
                broadcast({
                    action: 'update',
                    payload: {
                        entity: entity_id,
                        state: new_state.state,
                        attributes: new_state.attributes,
                    },
                });
            }
        });
        haSocket.on('close', () => {
            for (const [id, pending] of haPending) {
                clearTimeout(pending.timer);
                pending.reject(new Error('HA socket closed'));
                haPending.delete(id);
            }
            scheduleHaReconnect();
        });
        haSocket.on('error', (err) => console.error('Home Assistant WebSocket Error:', err));
    }

    if (HA_ENABLED) {
        console.log('Home Assistant sensor forwarding enabled');
        connectToHA();
        if (HA_WEATHER_ENTITY) {
            weatherTimer = setInterval(refreshWeatherForecasts, WEATHER_FORECAST_REFRESH_MS);
            if (typeof weatherTimer.unref === 'function') weatherTimer.unref();
        }
        // App-level ping + staleness check, since HA's ping/pong is a JSON
        // command over the same message stream, not a WS-protocol ping —
        // any inbound frame (including a plain state_changed) counts as
        // proof of life, same as the pong itself would.
        haHeartbeatTimer = setInterval(() => {
            if (haDisabled || !haSocket || haSocket.readyState !== WebSocket.OPEN) return;
            const socket = haSocket;
            const sentAt = Date.now();
            try { socket.send(JSON.stringify({ id: haMessageId++, type: 'ping' })); }
            catch (_) { return; }
            setTimeout(() => {
                // Only act if this is still the same connection attempt and
                // nothing at all arrived since the ping went out. Terminate
                // (not close) — a half-open peer won't ACK a close frame
                // either, and terminate() tears the socket down immediately.
                if (haSocket !== socket || haLastReceiveAt >= sentAt) return;
                console.warn(`[HA] No response within ${HA_PONG_TIMEOUT_MS}ms — forcing reconnect`);
                try { socket.terminate(); } catch (_) { try { socket.close(); } catch (__) { /* ignore */ } }
            }, HA_PONG_TIMEOUT_MS);
        }, HA_PING_INTERVAL_MS);
        if (typeof haHeartbeatTimer.unref === 'function') haHeartbeatTimer.unref();
    } else {
        console.log('Home Assistant sensor forwarding disabled (HA_URL and HA_TOKEN not configured)');
    }

    // Reap half-open sockets: ping every client each interval; one that hasn't
    // proven life (pong or any inbound frame) since the previous interval is
    // terminated, firing the normal close path.
    const heartbeatTimer = setInterval(() => {
        wss.clients.forEach((ws) => {
            if (ws.isAlive === false) { try { ws.terminate(); } catch (_) { /* ignore */ } return; }
            ws.isAlive = false;
            try { ws.ping(); } catch (_) { /* ignore */ }
        });
    }, HEARTBEAT_INTERVAL_MS);
    if (typeof heartbeatTimer.unref === 'function') heartbeatTimer.unref();

    function close() {
        clearInterval(heartbeatTimer);
        for (const t of connectedOffTimers.values()) clearTimeout(t);
        connectedOffTimers.clear();
        if (dataReloadTimer) clearTimeout(dataReloadTimer);
        if (dataWatcher) dataWatcher.close();
        if (orchestrator) orchestrator.close();
        if (mqtt) mqtt.close();
        haDisabled = true;
        if (haHeartbeatTimer) clearInterval(haHeartbeatTimer);
        if (weatherTimer) clearInterval(weatherTimer);
        if (haReconnectTimer) clearTimeout(haReconnectTimer);
        if (haSocket) {
            haSocket.removeAllListeners('close');
            try { haSocket.close(); } catch (_) { /* ignore */ }
        }
        wss.clients.forEach((client) => { try { client.terminate(); } catch (_) { /* ignore */ } });
        wss.close();
    }

    return {
        broadcast, close, orchestrator, mqtt,
        getTagLists, getRatioWindow: () => ratioWindow,
        getBlockedPosts, getBlockedTags,
        getSharedTags: () => sharedTags,
    };
}

module.exports = { setupBroker };
