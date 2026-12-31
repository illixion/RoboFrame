# psp-kiosk — RoboFrame client for the Sony PSP

Native homebrew slideshow client that turns a PSP into a RoboFrame
display. Fetches server-resized JPEGs from
imagemirror over WiFi, renders double-buffered at vsync with alpha
crossfades, and overlays a clock from the PSP's RTC. Video posts
(any container imagemirror indexes) and animated posts play as silent 12 fps
clips (animated posts as low-res GIFs where the server can't decode them
frame by frame):
imagemirror transcodes them to capped MJPEG (`/get?vcodec=mjpeg`, 15 s
max) and the PSP JPEG-decodes each frame on demand at 333 MHz, looping
until the next advance.

## How it works

- A background thread asks `/random?json=1` for a post id (retrying past
  video posts), then downloads `/get?id=…&width=480&height=272&lowmem=1`
  — the same server-side-resize path native-kiosk uses, so the PSP never
  decodes anything bigger than its 480×272 screen. Downloads land in
  imagemirror's `/history` under `device_id`.
- JPEG decode is libjpeg-turbo into one of two 512×512 textures; the GU
  crossfades between them. The render loop never blocks on the network,
  so the clock keeps ticking during downloads over 802.11b.
- Errors (WiFi loss, server down, HTTP failures) show as a status line
  and retry every 5 s — it self-heals like a photo frame should.

## Controls

| Button | Action |
| --- | --- |
| D-pad right | next image (steps forward through history first) |
| D-pad left | previous image (local history, up to 64 back) |
| R | Weather Forecast overlay (LEFT/RIGHT: Hourly/Daily, L: Alarms, R/O: close) |
| L | Alarm Manager (UP/DN: select, X: edit, START: on/off, TRIANGLE: add, SQUARE: delete, L/O: close) |
| X | save the current post (`/save`) — or **Snooze** when an alarm is ringing |
| O | block the current post (`/block`) — press twice to confirm — or **Dismiss** when an alarm is ringing / alert shown |
| TRIANGLE | tag-list picker (UP/DOWN cycle incl. auto, X apply, O cancel) — feeds `/random?list=N` |
| SQUARE | claim/release displaySync (drive every frame in the house) |
| START | pause/resume the dwell timer (standalone mode) — or **Dismiss** when an alarm is ringing |
| SELECT | quick button guide overlay (`X` inside toggles clock + weather HUD) |
| HOME | exit |

## Network Debug Console (`netdbg`)

Since the PSP Go!Cam occupies the same Mini-USB port used for USB file
transfers, `psp-kiosk` listens on TCP port `debug_port` (default `9999`;
set `debug_port=0` to disable):

```sh
nc <psp-ip> 9999
```

On connect it replays the recent log ring buffer and streams live logs.
Useful commands: `status`, `mem`, `cam`, `cam thresh <n>`, `cam pct <n>`,
`cam idle <sec>`, `cam sim`, `display on|off`, `bright <0..255>`,
`suppress on|off`, `next`, `reshuffle`, `text <msg>`, `dismiss`,
`play <url>`, `stop`, `alarm list|test|dismiss|add HH:MM`, `weather`,
`ui slideshow|weather|alarms`, `relaunch`.

You can also push updated binaries or configs over WiFi without unplugging
the camera:

```sh
python3 scripts/upload.py <psp-ip> EBOOT.PBP --relaunch
```

## Camera Motion Detection, Weather, Alarms & Speaker Audio

- **Go!Cam motion wake/sleep**: `camera.c` loads `USB_ACC` + `USB_CAM` and
  captures 160×120 JPEG frames at 3.75 fps, decodes luma via `turbojpeg`,
  and wakes/sleeps the LCD (via `kdisp.prx` on CFW) based on
  `cam_pixel_thresh`, `cam_motion_pct`, and `cam_idle_sec`. Gracefully
  no-ops when no camera is attached.
- **Weather Forecast**: parses the server's `weather` WebSocket frame
  (current conditions, metrics, hourly and daily forecasts) and renders
  crisp GU vector icons (no missing emoji in `ltn0.pgf`).
- **Alarm Clock**: persists up to 8 alarms in `alarms.cfg` next to the
  EBOOT, rings offline using a synthesized chime on `sceAudio`, wakes the
  screen bypassing `suppress`, and supports snooze (`X`) and dismiss
  (`O` / `START`).
- **Full Kiosk API**: handles `playback`, `tagLists`, `displayState`,
  `setBrightness` (software dim overlay), `setSuppress`, `showText`
  (with `bgColorHex` and optional `http://` JPEG `imageUrl`),
  `dismissText`, `playAudio` (WAV PCM and MP3 via `libmpg123`, 30 s cap),
  `stopAudio`, `weather`, `searchEmpty`, and `refresh`.

Save and block are the kiosk-tier HTTP routes, so the access token in
`config.txt` is all they need. History replays request `record=0` so
browsing back doesn't spam `/history`.

## WebSocket session (server-driven mode)

On boot the kiosk joins the broker at `ws://host:port/rpc/ws?token=…` as
a real slideshow session (`sessionId "main"`, channel = `device_id`):

- the **server** drives the cadence — `playback` frames push post ids,
  the PSP fetches the variant over HTTP and confirms with `imageReady`
  (video posts render via the MJPEG variant);
- `displayState { target, state }` turns the panel off/on remotely (HA
  light entity, same as node-display) — the PSP answers with `present`
  (parks the channel) and `reportDisplay` (feeds MQTT/HA);
- RIGHT sends `requestNext`, TRIANGLE's picker applies via `setTagList`,
  SQUARE claims/releases `displaySync`;
- if the socket drops, the kiosk falls back to its standalone HTTP
  dwell loop and reconnects with backoff — a rejected token (close
  1008) stops the retry per protocol.

Panel power uses `kdisp.prx`, a tiny kernel module wrapping
`sceDisplayEnable/Disable` (kernel-only) behind a user syscall. It only
loads under CFW; PPSSPP and OFW fall back to a soft black screen. Build
it with `make` (it's part of the default target) and ship it next to
EBOOT.PBP.

On **firmware 6.60** (`sceWlan_Driver` `text_size == 0x1925C`),
`kdisp.prx` also hooks `wlan.prx`'s internal HAL ioctls to lower Wi-Fi
TX power (3 dBm) and enable 802.11 PSM on connect (`wlan txpower <0..7>`,
`wlan psm <0..3> [param]` in `netdbg`), and patches out physical WLAN
switch flaps. These offsets are **6.60-specific** and safely no-op on
6.61 or other firmwares.

## Build

Needs the [pspdev SDK](https://github.com/pspdev/pspdev/releases)
(prebuilt archives exist for macOS arm64/x86_64 and Linux; extract to
`~/pspdev`):

```sh
export PSPDEV=~/pspdev PATH=$PSPDEV/bin:$PATH
make
```

Produces `EBOOT.PBP`.

## Configure

Copy `config.example.txt` to `config.txt` next to the EBOOT and fill in
`host`, `port`, `token` (imagemirror's `accessToken`). imagemirror must
be bound to a LAN-reachable address (`SERVER_HOST=0.0.0.0` or a LAN IP —
the default is localhost) — the PSP speaks plain HTTP only, so keep it
on a trusted network.

`wifi_profile` selects the PSP's saved infrastructure connection
(Settings → Network Settings; the first entry is 1). Remember the PSP
radio is 802.11b with WEP or WPA-PSK/TKIP only — no WPA2/AES — so it
needs a legacy-compatible SSID.

## Run in PPSSPP (development)

PPSSPP ≥ 1.19 (inet sockets), with networking enabled
(`ppsspp.ini` → `[Network] EnableWlan = True`):

```sh
PPSSPPSDL EBOOT.PBP
```

Two emulator quirks, both already handled:

- PPSSPP's VFS rejects intraFont's `sceIoOpen` on `flash0:`, so the app
  falls back to `ltn0.pgf` next to the EBOOT. Copy PPSSPP's substitute
  once: `cp <PPSSPP assets>/flash0/font/ltn0.pgf .` (real hardware uses
  the firmware font and needs no file).
- PPSSPP's inet sockets are effectively non-blocking; the HTTP client
  select()s and retries on EAGAIN, which is also correct on hardware.

## Run on a real PSP

Any PSP with custom firmware (ARK-4 etc.). Copy the folder to the
memory stick and add the config:

```
ms0:/PSP/GAME/pspkiosk/EBOOT.PBP
ms0:/PSP/GAME/pspkiosk/config.txt
```

Launch from the XMB Game menu.

## Gotchas for future work

- intraFont re-enables GU_DEPTH_TEST after every print; the frame loop
  disables it each frame or everything else drawn is culled (the depth
  buffer is never cleared).
- The GE reads textures around the CPU cache: `sceKernelDcacheWritebackRange`
  after decode and `sceGuTexFlush` after `sceGuTexImage` are both required.
- `PSP_O_RDONLY` socket timeouts: PSP's `SO_RCVTIMEO` takes a u32 in
  microseconds, not a `struct timeval`.
