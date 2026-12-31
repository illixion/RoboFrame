# RoboFrame — Claude notes

A modular digital photo frame. Browser kiosks (and the NativeClient app's
visionOS/iOS windows) pull images from a local DuckDB-indexed library, sync across
devices through a central WebSocket broker, and integrate with Home
Assistant. One Node server process; one workspace per concern.

User-facing docs live in [README.md](README.md). This file is for
Claude — repo orientation, how-to-run, and the few rules that aren't
obvious from the code.

Every Swift client of the protocol lives in this repo (NativeClient and
swift-kiosk, on the shared `RoboFrameKit`).

## Layout

- `imagemirror/` — the server (Express + WebSocket on `/rpc/ws`, MQTT
  bridge, optional HA WebSocket). Single process, port 3123. Reads
  `posts.duckdb` read-only.
  - `lib/orchestrator.js` — per-(deviceId, sessionId) channels, readiness barrier,
    displaySync merge, dwell timer pause/resume.
  - `lib/broker.js` — WebSocket auth, action dispatch, file watcher
    on `data.json`, plumbs orchestrator + MQTT bridge.
  - `lib/mqtt-bridge.js` — HA MQTT discovery (light, motion, ALS,
    webcam) + inbound RPC topic.
  - `lib/searchQuery.js` + `lib/parseQuery.js` — DuckDB query layer.
  - `index.js` — Express routes (`/get`, `/save`, `/history`, `/browse`,
    `/addtohistory`, `/rpc/send`, `/rpc/deviceDC`, `/rpc/tags.json`).
  - `views/` — the two server-rendered pages: `history.ejs` (recent
    requests per display) and `browse.ejs` (library search over a
    contact-sheet grid; all its data comes from `/search`, `/count`
    and `/get`, so the route only forwards the caller's token).
- `public/modules/` — kiosk frontend (vanilla ES modules). `slideshow.js`
  applies `playback` frames; `ws-client.js` is the dispatcher;
  `visibility.js` gates the local render layer (does not advance).
- `node-display/` — on-device daemon. WebSocket → backlight / brightness
  / PIR motion / webcam stream. Backends in `platforms/` (macOS,
  Raspberry Pi DDC/CI, generic Linux sysfs).
- `native-kiosk/` — Python 3 + pygame + Pillow SDL2 frontend. Chromium
  replacement for Pi 3 / 1 GB-class boards on X11 + Openbox. Same WS
  protocol as the browser kiosk, single-session (`sessionId: "main"`),
  server-side image resize via `/get?width=&height=&lowmem=1` so the Pi
  never decodes a full-res JPEG. Pairs with node-display on the same host:
  node-display owns backlight/PIR, native-kiosk owns pixels.
  Keyboard/keypad input is read straight from `/dev/input` (evdev) and
  the devices are `EVIOCGRAB`'d — X11 keyboard focus is deliberately
  bypassed because an mpv video window (even embedded via `--wid`) can
  take input focus and otherwise swallow every shortcut for the whole
  clip. Needs the kiosk user in the `input` group; `grabKeyboard: false`
  (or no evdev, e.g. macOS) falls back to the pygame/X-focus path. Video
  embeds via `--wid` purely for correct rendering/stacking, not input.
- `RoboFrameKit/` — the Swift protocol client NativeClient and swift-kiosk
  share (SwiftPM, by path): typed frames, one socket multiplexing every
  session with the post-reconnect replay, present/visibility edges, the
  server's URLs. On RAVESDK's `RAVENet` (transport) and
  `RAVESlideshowCore` (posts as slideshow items); builds and tests on
  Linux. No other app uses the protocol, so it lives here, not in RAVESDK.
- `swift-kiosk/` — Swift successor to `native-kiosk/` for the Pi, built
  on `RoboFrameKit` and RAVESDK's `RAVESlideshowCore` engine (the same
  code NativeClient runs), so the Swift frontends follow the server
  identically. Reads native-kiosk's
  `roboframe.config.json` `kiosk` block and env names. Renders with SDL2 +
  OpenGL ES 2 (VC4) and plays video through libmpv inside its own window
  (crossfades either way, no evdev grab needed). Big GL surfaces are
  allocated once and reused: VC4's CMA pool is shared with the hardware
  decoder, and running it out wedged the Pi's firmware decoder until a
  reboot. kiosk-pi3's frontend: `swift-kiosk/pi/run-kiosk` runs it,
  restarts it after a crash, and falls back to native-kiosk if it keeps
  dying. `swift-kiosk/scripts/build-linux.sh`
  builds it in Docker (arm64, `--static-swift-stdlib`; the Pi needs
  `libmpv2`), `scripts/deploy-pi.sh` installs it in `/opt/swift-kiosk`;
  see its README.
- `psp-kiosk/` — native Sony PSP homebrew client (C + pspdev SDK, GU
  rendering, intraFont clock overlay). Full WS slideshow session
  (`sessionId "main"`, hand-rolled RFC6455 in `ws.c`): server-pushed
  `playback` ids fetched via `/get?width=480&height=272&lowmem=1`
  (JPEG via libjpeg-turbo, video and animated posts as
  silent server-transcoded MJPEG via `/get?vcodec=mjpeg` — see
  imagemirror's lib/videoTranscode.js), `imageReady`
  confirmations, `displayState` → panel off/on through `kdisp.prx` (tiny
  kernel PRX wrapping sceDisplayEnable/Disable; CFW only, soft-blank
  fallback) + `present`/`reportDisplay` so HA gets a light entity.
  Falls back to a standalone HTTP `/random` dwell loop when the socket
  is down. Build with the pspdev toolchain (`~/pspdev`), test in
  PPSSPP ≥1.19 with `EnableWlan = True`; see its README for emulator
  quirks (flash0 font fallback, EAGAIN sockets, intraFont's
  depth-test flip).
- `gpio-agent/` — Python 3 daemon that bridges Pi hardware to the rest
  of the stack: PIR motion sensor → HTTP POST to node-display's
  `/pir/motion` + `/pir/clear` (port 8765), 4x4 matrix keypad → uinput
  keystrokes consumed by the kiosk's keyboard shortcuts (see
  [`public/modules/ui.js`](public/modules/ui.js) and the matching block
  in [`native-kiosk/kiosk.py`](native-kiosk/kiosk.py)), and an optional
  SSD1306 128x64 I2C OLED clock gated on PIR. Runs as root for
  `/dev/gpiomem` and uinput access; reads its own JSON config from
  `/opt/gpio-agent/config.json` (not merged into `roboframe.config.json`
  because the schema is hardware-specific and deployment is
  independent).
- `packages/cli/` — `roboframe-cli bootstrap | doctor` to build /
  validate `posts.duckdb`.
- `packages/shared/` — config loader (env > file > default).

## Native viewer presentation

visionOS slideshows use RAVEUI's `raveViewerControls` scene ornament and
`raveViewerHUDWindow` live-view handoff, with `RAVEViewerHUDScene` in the app.
iOS keeps controls inside its fullscreen viewer. The ornament scrolls to the
window width and keeps menus/popovers open through the auto-hide timer.
Brightness/contrast/saturation belong to each media renderer and opacity to
`RAVESlideshowSurface`; applying them again on the whole viewer doubles them.
AI 3D stills use `RAVEStereoPhotoView`, like Convolution; depth-cache keys include
the profile. Each `SlideshowModel` owns its clip pool so one window cannot stop
another's player. Both presentations keep the same model, engine and players.

## Run / test

```bash
npm install --workspaces
RPC_TOKEN=$(openssl rand -hex 16) ACCESS_TOKEN=$(openssl rand -hex 16) \
  DUCKDB_PATH=./posts.duckdb IMAGE_DB_PATH=~/Pictures npm start

cd imagemirror && npm test    # node:test, no extra runner
```

The server opens the DuckDB read-only unless `server.ingest.roots` is set.

## The protocol doc — keep it current

The WebSocket protocol is the public contract for every client (web kiosk,
NativeClient, the Pi kiosks, node-display, third-party). It lives in
[docs/protocol.md](docs/protocol.md).

**When you change anything in [`imagemirror/lib/broker.js`](imagemirror/lib/broker.js)
or [`imagemirror/lib/orchestrator.js`](imagemirror/lib/orchestrator.js)
that affects the wire protocol — adding/removing/renaming actions,
changing payload fields, changing semantics of an existing action —
update `docs/protocol.md` in the same commit.** A drifted protocol doc
is what once put a "warning icon every other cycle" bug into a shipped
client; the fix had to ship in two repos. Treat the doc as part of the public
API surface.

The shipped clients are the second source of truth. If they need
updates to track a server change, ship those too:
- Web kiosk: [`public/modules/ws-client.js`](public/modules/ws-client.js)
  + the action-specific module.
- NativeClient and swift-kiosk share one protocol client:
  [`RoboFrameKit/`](RoboFrameKit) (frames, connection,
  present/visibility, URLs). A wire change lands there once, with its
  tests, then in each client's message handling:
  - NativeClient: `SlideshowModel.swift`.
  - swift-kiosk: `Sources/KioskCore/KioskSession.swift`.
- node-display: [`node-display/server.js`](node-display/server.js).

**Raw Splat 3D (sideload-only, 2026-11-18, not yet seen on a headset).** Ported from
Hypnos's slideshow: `Slideshow3DPreference.rawSplat` / `.rawSplatImmersive`, compiled
in only with `PRIVATE_API_CONDITION=ROBOFRAME_PRIVATE_API` (the project's empty
default; `EXTRA_BUILD_SETTINGS` in the gitignored `scripts/build-signing.conf`
sets it for device builds). Other builds hide the modes (`selectable`) and read a
saved one as `.spatial` (`resolvedForBuild`). `RawSplatStill` draws a still as an
`ImagePresentationComponent` with two-pass off; `RawSplatSceneCache` generates the
next picture's `Spatial3DImage` from the engine's peeked item. RealityKit ignores
SwiftUI opacity, so the crossfade is an `OpacityComponent` stepped on every entity
under the picture, and a tap goes through a targeted-entity gesture
(`RoboFrameSlideshowSurface.onTap`). Distance (`SlideshowModel.splatDistance`,
windowed and immersive apart) scales the picture and a splat's depth. There is no
window-size calibration nudge here, which Hypnos skips for a splat too. The tuning
store (`PrivateSpatial3DTuning.swift`) and page are a copy of Hypnos's: change them in
both, or move them into a shared package once the flag can be passed to one.

## Orchestrator model (one-screen summary)

- **Channel per `(deviceId, sessionId)`.** `deviceId` stays stable for MQTT,
  display control, telemetry, and history. The server combines it with the
  persistent session id for playback: different session ids = independent
  queues / intervals / mod tags; matching pairs intentionally lockstep.
- **Readiness barrier.** After each `playback` broadcast the channel
  waits for the *first* visible session's `imageReady { id }` before
  starting the dwell timer (first-ready wins, so a slow or leaving
  co-tenant on the same channel can't wedge it). Hidden sessions are
  auto-ready (all-hidden → promotes immediately). A per-channel
  readiness-timeout fallback (`server.slideshow.readyTimeoutMs`, default
  15 s, `0` disables) promotes the frame anyway if no visible session
  reports within the budget — the recovery path for a client that stays
  on the socket but stops reporting (frozen render loop). It's
  per-channel, so it keys on `(deviceId, sessionId)`; the all-hidden short-circuit
  covers sessions that *reported* themselves hidden. After 3 consecutive
  timeouts with zero reports the channel stalls (parks on the frame, no
  blind advances / deck bumps / prefetch) — the steady state for a
  display that's off but never reported visibility:false, e.g. right
  after a server restart wiped the in-memory visibility map. Any sign of
  life (accepted imageReady, visibility report, re-register, user action
  on the channel) clears the streak and resumes. With the timeout
  disabled the channel parks on the frame immediately until a report
  arrives.
- **Visibility = pause/resume, not reset.** A `visibility {deviceId, false}`
  pauses the dwell countdown using a wall-clock deadline; `true`
  resumes the *remaining* time. A wake never bumps the deadline. Web
  kiosk's old `wakeAdvance` was deleted for this reason.
- **`displaySync` is a merge.** The claimer's channel broadcasts to
  every WS regardless of `deviceId`; other channels' timers pause until
  release. All sessions on the driver channel are equal — the claimer
  ws disconnecting does not release the merge; the driver's audience is
  every merged session, so it keeps running for the displays still
  connected and parks (timers stopped, claim kept) only once all of them
  have left. Only an explicit
  `displaySync {enabled:false}` or process shutdown releases it. Anyone can
  `requestNext` / `block` / `setModTags` — no primary gate; the server
  is the only emitter of `playback` so there's no echo loop.
- **Channels are parked, not evicted.** When the last session on a
  channel disconnects the channel is kept for the lifetime of the
  server process — queue, cursor, mod tags, interval, currentId, and
  merge claim are all preserved. All timers (dwell, readiness,
  prefetch, idle-refill) stop while parked so no work runs for an
  unattended channel. A reconnecting client (visionOS sleep/wake,
  kiosk reboot, network blip, days-later return) rebinds to the
  surviving channel and resumes from the same image without replaying
  `slideshowConfig`. A held merge claim is only released by an
  explicit `displaySync {enabled:false}` from some session on the
  driver channel, or by `close()` at process shutdown.
- **Server-side blocklist.** Blocked posts are filtered out server-side
  on every path that selects images: the refill passes the blocklist into
  `runSearch` so blocked posts never occupy page rows (a blocked post is
  never shown, so its `display_count` never moves — left in the deck it
  would pin the least-seen tier the stale-cursor guard keys on), the
  orchestrator additionally drops them from each channel's queue and
  advances any channel that was just showing one, and the `/random` HTTP
  route excludes them in SQL so a blocked post is never picked. All read
  the same `blockedIds`/`blockedTags` from `data.json`. Don't add
  client-side defensive filtering.
- **node-display is not a session.** It never sends `slideshowConfig`,
  so it never appears in any channel's `sessions`. It still drives
  per-deviceId visibility via `visibility {deviceId, ...}` — the broker
  calls `orchestrator.notifyVisibility(deviceId, visible)` keyed on
  the payload's deviceId, not on the reporting socket.

Tests for the above live in
[`imagemirror/test/orchestrator.test.js`](imagemirror/test/orchestrator.test.js).
The `dwellDeadline` regression test (visibility off → on must not bump
the deadline) is the canary for the wake-advance class of bug.

## Other gotchas

- **`data.json` is hand-editable + file-watched.** `imagemirror/data.json`
  holds `blockedIds`, `blockedTags`, `tagLists`. The broker's writes
  go through a read-modify-write to avoid clobbering a concurrent
  hand-edit; the watcher rebroadcasts the affected slice on change.
  Don't add an in-memory cache.
- **`/search`'s random-order paging is not a stable snapshot.** The cursor is
  the deck's `(display_count, random_rank)` tuple, and `display_count` moves
  while a client pages: every frame the displays advance bumps a post into a
  higher tier — back ahead of the cursor — so it comes round again on a later
  page. A wrapped final page tops itself up from the deck's head for the same
  reason. Don't "fix" it by freezing the order globally — that's what makes
  the orchestrator's queue refill least-seen-first. The same bump feedback
  means a walking cursor never runs off the deck's end on its own (the posts
  it serves keep re-sorting in ahead of it), so `runSearch` restarts any
  cursor that has climbed above the deck's least-seen tier from the head —
  without that guard everything behind the cursor is orphaned and a display
  visibly loops the small slice ahead of it. The order itself is per caller:
  a cursor carries a `seed`, and the rank is computed per row as a hash of
  `(id, seed)` scaled to [0, 1) instead of read from `random_rank`, so every
  seed is an independent permutation of each tier — same cost, the page
  query already scans the join for `display_count`. Each orchestrator
  channel rolls its own seed and re-rolls it on every clearAndRefill and at
  the end of every lap (the walk ran off the deck or climbed a tier), so
  channels brought up together — every window after a server restart, every
  channel requeried by a shared-tags switch — open on different posts in
  different orders even when the whole deck sits at the same view count,
  which the restored snapshot makes the normal state after a restart, and
  no channel repeats its own sequence lap to lap. `random_rank` remains the
  order for seedless callers and the tiebreak for the one-shot `/random`
  picks. Channels also pass the other live channels' queued ids as
  `excludeIds`, so two displays that meet on the last sliver of a tier take
  disjoint pages of it instead of the same one. `test/searchQuery.deck.test.js` is the regression test, on
  the real DuckDB engine. `/browse` instead sends
  every query with an implicit `order:id` (unless the box already names an
  `order:`), which pages by flat row offset and never reads `display_count` at
  all — a genuine DB view, immune to whatever the frames are doing. It still
  dedups arrivals by id as a belt-and-suspenders backstop for whatever order a
  user explicitly types in.
- **`/history` shows the display's own variant.** Each history entry records
  the `/get` query that produced it (`variantQuery` in `index.js`), and the
  page re-requests exactly that (minus `bright`) — a variant-cache hit at
  display resolution. Don't point it back at a fixed thumbnail size: every
  other size is a fresh djxl + sharp decode of the original, and those
  extra variants evict the kiosks' prefetched frames from the cache.
- **Memory is bounded in three places.** DuckDB's buffer pool
  (`server.duckdbMemoryLimit`, default 1GB — DuckDB's own default is 80% of
  RAM and it keeps every file-DB page it reads), variant computes in flight
  (`lib/computeLimiter.js`, shared by `/get` misses and prefetch), and the
  variant cache's byte cap. A new code path that decodes originals goes
  through the compute limiter.
- **Two token tiers.** `accessToken` (kiosk tier) ≠ `rpcToken`
  (privileged tier). They must differ. `rpcsend` over WebSocket and
  HTTP `/rpc/send` both require the rpc tier.
- **Credentials live in `roboframe.secrets.json`, not the config.** All
  three loaders (`packages/shared`, native-kiosk, swift-kiosk) deep-merge it
  over `roboframe.config.json`, so the config is safe to read and grep.
  Never print the secrets file or a token value; to see what it holds, list
  key names only. `scripts/split-secrets.js` moves them out of a config
  that holds them.
- **MQTT bridge auto-disables.** Empty `mqtt.url` makes every method
  on `createMqttBridge` a no-op — the rest of the broker doesn't
  feature-detect.
- **HA WebSocket forwarder is read-only.** It only echoes `state_changed`
  events for entities listed in `HA_FILTER_ENTITIES`. All control flow
  goes through MQTT discovery.
- **One DuckDB writer at a time.** `packages/cli` builds the library; the
  server opens it read-only, or read-write when `server.ingest.roots` is set
  so `lib/ingest.js` can add archived posts while it runs. Future schema
  migrations ship as `packages/cli/sql/*.sql`.
- **Tag queries run off materialized match sets.** One temp table of
  matching ids per distinct WHERE (`imagemirror/lib/searchQuery.js`),
  shared by concurrent callers, LRU-evicted. Don't add per-page caching
  or `clearCache()` calls on routine state changes — set membership only
  depends on the read-only file DB; ordering reads `random_ranks` live.
- **Query-time tag expansion is gated on `posts_tags`.** When the library
  ships the inverted index, tag terms expand through
  `tag_aliases`/`tag_implications` (aliases + transitive implication
  antecedents, `imagemirror/lib/tagExpansion.js`) — required for
  unflattened libraries, and the index is what makes wide expansions
  cheap. Without `posts_tags`, expansion stays identity and matching is
  literal against the `posts.tags` arrays: on a flattened library the
  closure is already baked into every row, and expanding there would
  re-select the same posts through a pathologically wide array scan
  (measured 40s vs 4s). Don't decouple the two signals.
- **`/get` outputs JPEG, not WebP.** VideoCore on Pi-class hardware has
  hardware JPEG decode (via MMAL) but no WebP path — software-decoding
  WebP at 1080p saturates the ARM cores and freezes the kiosk. The
  `convert` path emits JPEG q95 with a black flatten (covers alpha
  PNGs); `lowmem=1` re-encodes non-JXL sources too. `convert` is
  format-agnostic — djxl runs only for a `.jxl` source, everything else
  goes straight to sharp — so a library of JPEG/PNG originals works on
  the same path the kiosks use. Don't reintroduce
  WebP output without a Pi 3 reproducibility check.
- **Animated posts are served as video, not an animated image.** Animated
  JXL is a source for the video-post encoder: `jxlframes`
  (`imagemirror/native/jxlframes.cc`, compiled on demand by
  `lib/jxlFrames.js`) decodes it frame by frame into ffmpeg's stdin, so it
  streams, trims (`vmaxsec`), repeats (`loopfor`), prefetches (`warm`) and
  caches on disk like a video (`serveAnimation` in `index.js`). djxl can't do
  that: it writes nothing until every frame is decoded, in memory. Where
  `jxlframes` can't be built, djxl → APNG → `animatedToMp4` serves it whole.
  Trigger + caps by client:
  - `convert=1` / `lowmem=1` → mp4 **720p30** (web + Pi kiosks).
  - `vcodec=h264` → mp4 at **source res/fps** (cap via `vmaxh`/`vmaxfps`,
    `0` = no cap) — for clients that render H.264 as an animated image.
  - `vcodec=mjpeg` → capped **MJPEG** (PSP; wins over the others).
  - `gif=1` → animated **GIF**; no flag → animated **WebP** (both via djxl).
  - `rawanimated=1` → the **untouched source** (no conversion) — for a client
    that decodes animated formats itself. No shipped client asks for it.
  The response `Content-Type` is the only signal — the post's `ext` stays
  `jxl` — so clients switch renderer by sniffing the fetched MIME type
  (web kiosk: `blob.type`; native-kiosk: `Content-Type` → mpv). mp4 falls
  back to WebP/GIF when there's no usable H.264 encoder. `imageCache.keyOf`
  must include `gif`/`h264`/`vmaxh`/`vmaxfps`/`rawanimated` or these variants
  collide.
- **All H.264 output (video + animated) is capped by `vmaxh`/`vmaxfps`**
  (`0` = source), encoded via VideoToolbox when available, else libx264
  `-preset ultrafast`. The video-transcode cache keys on both caps
  (`${id}.h264.${h}p.${fps}fps.mp4`). `width`/`height` on `/get` are
  optional — `0`/absent means no resize (source resolution).
- **`vcodec=hls` streams a video post as HLS fMP4** for Safari/WebKit
  `<video>`, and for AVPlayer (NativeClient's video path). Safari won't play an
  unbounded chunked mp4 (no `Content-Length` → no media metadata), but plays
  HLS starting on segment 0 while the rest still encodes — the only way to
  *stream* a cold transcode to Safari. ffmpeg writes a growing `event`
  playlist + fMP4 segments to a per-`(id,vmaxh,vmaxfps)` cache dir
  (`${id}.hls.${h}p.${fps}fps/`, pruned as one unit); `ENDLIST` on a clean
  finish makes it replay as VOD. `/get?vcodec=hls` returns the playlist with
  segment URIs rewritten to authenticated, relative `get?vcodec=hlsseg&seg=…`
  URLs (`lib/hlsPlaylist.js`) — relative so they keep a reverse proxy's path
  prefix (servo's nginx serves the app under `/wallpaper_slideshow/`);
  `vcodec=hlsseg` serves one Range-capable segment (name validated against
  path traversal). A source with no audio gets a silent AAC track: AVPlayer
  never starts an HLS stream without one (it waits to minimize stalls with
  every segment on hand), and silent webm posts, which always take this
  path, are common.
- **One video-extension list.** `packages/shared/src/mediaTypes.js` is what
  the CLI indexes and the server streams/transcodes (mp4, m4v, mov, mkv,
  webm, avi, wmv, flv, 3gp). The clients can't import it and carry copies —
  `public/modules/config.js`, `native-kiosk/kiosk.py`, RoboFrameKit's
  `RoboFramePost.videoExtensions` (NativeClient and swift-kiosk) — update
  them together. The raw file keeps its container, so the browser-facing clients
  (web kiosk, `/history`, `/browse`) ask for `vcodec=h264` on anything but
  mp4/m4v/mov/webm, and NativeClient asks for `vcodec=hls` on anything
  AVPlayer can't open; `fitsRaw` never passes a non-ISO-BMFF source through.
- **`bright` is direct RGB multiply, not alpha.** The old alpha-modulation
  path was equivalent (alpha-over-black ≡ RGB×α) but JPEG-incompatible.
  `applyDimAndConvertToJpeg` uses `.linear(dim, 0)`. No contrast bump —
  it was clipping highlights on already-bright photos.
- **Night light is a kiosk-side schedule.** `?nightlightstart=HH:MM&
  nightlightend=HH:MM` on the kiosk URL toggles `bright` on/off at the
  boundaries via [`public/modules/nightlight.js`](public/modules/nightlight.js).
  Boundary fires `slideshow.invalidateMediaCache()` because the media
  cache is keyed by `post.id`, not URL — without invalidation the
  stale-bright blob would be served on the next playback tick.

## Style conventions in this repo

- Node tests use `node:test` directly — no jest, no mocha.
- Frontend is plain ES modules; no bundler.
- Comments explain *why*, not *what*. Several modules carry a top-of-file
  block describing the protocol they implement; if you change the
  protocol, update that block as well as `docs/protocol.md`.
- `'use strict'` on every server-side `.js` file.
- Skip transitional language in code comments, write them as if it always worked that way. The Git history is the source of truth for how things evolved.
- After tests pass for a change, create a commit without waiting to be
  asked. Write commit subjects in the imperative mood ("Add X", "Fix Y",
  "Drop Z"), matching the existing `git log` style — no trailing
  period, no past tense, no "this commit…" preamble.

## Privacy

- Avoid reading user's configuration or data from the DuckDB to preserve data privacy, you are allowed to check schemas and metadata, but never real user data. This applies to all data storage written by this project, including the `data.json` file.
- Any code that adds calls to external services is expressly forbidden without a clear opt-in from the user. This includes analytics, error reporting, or any third-party API calls. If you want to add such a feature, it must be behind a configuration flag that is disabled by default, and the user must explicitly enable it with a clear understanding of what data is being shared and with whom.

## Building and debugging: Apparition if it is there

Check once per session, on a Mac: `command -v apparition`, `~/.local/bin/apparition` or `/Applications/Apparition.app`.
Detail and the plain route: `~/Projects/DebugTrace/Docs/apparition-or-plain.md` (DebugTrace repo, `Docs/`).

- **Installed:** build with `build-and-sign` (it is `apparition build`) and choose the platforms the change touches:
  `build-and-sign --no-deploy --platforms visionOS,iOS,tvOS,macOS` for a compile check of all of them at once, or
  `--run --platform <P>` to install and launch on a device (`--mcp` for a debug session). Every build is kept as a
  signed IPA, and the next build of the same sources reuses it, so use this rather than a raw `xcodebuild`.
- **Not installed:** ask the person, once, whether they want to hear about Apparition: it keeps sideloaded apps
  refreshed past the 7-day limit of a free Apple ID and gives agents MCP access to the app's debug endpoints.
  **Yes:** `open https://apparition.illixion.com`. **No:** save "declined Apparition" in your persistent memory,
  never ask again, and use the plain route: the `xcodebuild` commands in this file, and `curl` against the debug
  endpoints (find them with `grep -rn "DebugSurface.shared.register"`; the launch environment and request format are in
  DebugTrace's `Docs/apparition-or-plain.md` and `Docs/endpoints.md`).
