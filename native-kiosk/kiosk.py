#!/usr/bin/env python3
"""
RoboFrame native kiosk — SDL2-based frontend for memory-constrained boards
(Pi 3 et al.) where Chromium is unaffordable.

Implements the RoboFrame WebSocket protocol from the kiosk side (see
docs/protocol.md). One process per logical display; pairs with node-display
running alongside it on the same host (this process renders pixels; that
process drives backlight, PIR, brightness).

Protocol summary as implemented here:
  - Connect to ws://host:port/rpc/ws?token=<ACCESS_TOKEN>.
  - On open: slideshowConfig { deviceId, interval, width, height, ratio,
    convert, bright }, then visibility { deviceId, visible: true }, then
    getDisplayState { target: deviceId }.
  - On every `playback` frame whose `current` is an image: fetch via HTTP
    /get (server-resized, lowmem JPEG), blit fullscreen, then send
    imageReady { id }.
  - On every `playback` frame whose `current.ext` is a video (VIDEO_EXTS):
    stream it straight from /get into a fullscreen mpv process (no decode
    in-process, no blob cache), then send imageReady { id, durationMs } so
    the server sizes the dwell to the clip. A clip that fits the interval
    loops; a longer one plays once and holds its last frame until the
    server advances (mirrors the web kiosk's <video> loop rule). The clip
    length comes from the frame's `current.durationMs` (indexed server-
    side); mpv is only queried for it when the frame omits it. This matters
    because `vcodec`/`hwdec` ask /get for a live H.264 <=1080p transcode
    (Pi VideoCore does H.264 only) whose fragmented MP4 carries no duration
    in its header — querying mpv would see 0 and advance mid-clip.
  - Prefetch first `upcoming` image in the background (bounded to 1 to keep
    decoded-blob RAM low on Pi 3). Videos are never prefetched.
  - On `displayState { state: off, target: <us> }`: blank to black, pause
    fetching, tear down any playing video. On `on`: resume by re-applying
    the last playback frame.
  - On `refresh`: re-exec self (matches kiosk page-reload semantics).
  - Effect frames render out-of-band, on top of the slideshow: playVideo /
    playAudio spawn mpv, showText paints a pygame overlay, and the matching
    stop/dismiss frames tear them down. A screen-covering effect (playVideo,
    showText) pauses the slideshow video, which resumes when the effect
    clears.

Runtime dependency: mpv on PATH for any video/audio playback. Without it,
video posts report ready (so the channel isn't wedged) but show black.

What this client deliberately does NOT do:
  - Run its own dwell timer (server owns cadence).
  - Wake-advance on visibility changes (see "Visibility never resets the
    timer" in docs/protocol.md).
  - Filter against a local blocklist (server-only).
  - Carry a 5+ image prefetch buffer (Pi 3 OOMs).
"""

import datetime
import io
import json
import logging
import math
import os
import queue
import re
import selectors
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
from pathlib import Path

# mpv's fullscreen window takes focus whenever a video plays; SDL's default
# for focus-lost FULLSCREEN windows is to iconify, and nothing ever restores
# an iconified kiosk window — every photo after the first video would paint
# into an unmapped window (physical screen: black). Must be set before
# pygame.display.init().
os.environ.setdefault("SDL_VIDEO_MINIMIZE_ON_FOCUS_LOSS", "0")

import pygame
import requests
import websocket
from PIL import Image

# Optional: kernel-level keyboard capture (Linux only). When present the
# kiosk reads and EVIOCGRABs the input devices directly instead of relying
# on X11 keyboard focus — see KeyboardGrabber. Absent on macOS dev boxes,
# where we fall back to pygame's KEYDOWN (X focus) path.
try:
    import evdev
    from evdev import ecodes as ecodes
except Exception:
    evdev = None
    ecodes = None

log = logging.getLogger("kiosk")


class _RedactTokens(logging.Filter):
    """Blank `token=` query values in every log line. requests' HTTPError
    messages and the playVideo/playAudio URLs carry the access token, and
    this journal is shipped off-box."""

    _RE = re.compile(r"(token=)[^&\s'\"]+")

    def filter(self, record):
        msg = record.getMessage()
        redacted = self._RE.sub(r"\1REDACTED", msg)
        if redacted != msg:
            record.msg, record.args = redacted, None
        return True

KIOSK_SESSION_ID = "main"
SESSION = requests.Session()

# The server's video containers (packages/shared/src/mediaTypes.js). mpv
# plays every one of them from the raw file.
VIDEO_EXTS = frozenset(("mp4", "m4v", "mov", "mkv", "webm", "avi", "wmv", "flv", "3gp"))

# Depth of the client-local "previous" stack (LEFT arrow). See _show_previous.
HISTORY_MAX = 100


# ---------- config ---------------------------------------------------------

def _walk_for_config():
    if env := os.environ.get("ROBOFRAME_CONFIG"):
        p = Path(env).resolve()
        return p if p.exists() else None
    here = Path.cwd().resolve()
    for _ in range(6):
        cand = here / "roboframe.config.json"
        if cand.exists():
            return cand
        if here.parent == here:
            break
        here = here.parent
    return None


def _secrets_path(config_path):
    """roboframe.secrets.json: ROBOFRAME_SECRETS, else beside the config or
    beside the file the config links to."""
    if env := os.environ.get("ROBOFRAME_SECRETS"):
        return Path(env).resolve()
    if config_path is None:
        return None
    for folder in dict.fromkeys((config_path.parent, config_path.resolve().parent)):
        cand = folder / "roboframe.secrets.json"
        if cand.exists():
            return cand
    return None


def _read_json(path):
    if path is None:
        return {}
    try:
        return json.loads(path.read_text())
    except Exception as e:
        # Names the file and the parse position, never its contents.
        log.warning("Failed to read %s: %s", path, e)
        return {}


def _deep_merge(base, over):
    """Objects merge key by key; anything else in `over` replaces `base`."""
    out = dict(base)
    for key, value in over.items():
        if isinstance(value, dict) and isinstance(out.get(key), dict):
            out[key] = _deep_merge(out[key], value)
        else:
            out[key] = value
    return out


def load_config():
    """Mirror packages/shared resolution:
    env > roboframe.secrets.json > roboframe.config.json > default."""
    path = _walk_for_config()
    raw = _deep_merge(_read_json(path), _read_json(_secrets_path(path)))
    kiosk = raw.get("kiosk", {}) or {}
    display = raw.get("display", {}) or {}

    def pick(env_name, *fallbacks):
        v = os.environ.get(env_name)
        if v is not None and v != "":
            return v
        for f in fallbacks:
            if f not in (None, ""):
                return f
        return None

    ws_url = pick("WS_URL", kiosk.get("wsUrl"), display.get("wsUrl"),
                  "ws://localhost:3123/rpc/ws")
    access_token = pick("ACCESS_TOKEN", raw.get("accessToken"), "")
    device_id = pick("DEVICE_ID", raw.get("deviceId"), "screen1")
    interval = int(pick("INTERVAL", kiosk.get("interval"), 15000))
    bright = str(pick("BRIGHT", kiosk.get("bright"), "0")).lower() in ("1", "true", "yes", "on")
    lowmem = str(pick("LOWMEM", kiosk.get("lowmem"), "1")).lower() in ("1", "true", "yes", "on")
    # Video delivery/decode tuning. `vcodec` asks /get for a hardware-
    # decodable transcode ("h264"; empty string = raw file, the server also
    # falls back to raw when it has no ffmpeg). `hwdec` is passed to mpv
    # --hwdec; on a Pi under X11 "v4l2m2m-copy" is the reliable choice
    # ("no" = software decode).
    vcodec = pick("VCODEC", kiosk.get("vcodec"), "h264") or ""
    if vcodec.lower() in ("0", "no", "none", "off"):
        vcodec = ""
    hwdec = pick("HWDEC", kiosk.get("hwdec"), "no")
    # Cap the transcode height (`vmaxh` on /get). Default 720 for the Pi-class
    # target: a Pi 3's bcm2835 decoder sustains 720p30 with ~9x realtime
    # headroom but only ~realtime at 1080p, where real content stutters. A
    # roomier board can set 1080 to keep full resolution.
    video_max_height = int(pick("VIDEO_MAX_HEIGHT", kiosk.get("videoMaxHeight"), 720))
    # mpv's network demuxer cache. mpv's own defaults (150 MiB ahead + 50 MiB
    # behind) let a single long clip pull ~200 MB into a 1 GB board. The
    # back buffer must still hold a whole short clip for --loop-file to
    # rewind in-cache on a live (non-seekable) transcode stream; at the
    # server's 720p budget (5 Mbit/s) 32 MiB covers ~50 s.
    mpv_cache_ahead = str(pick("MPV_DEMUXER_MAX_BYTES", kiosk.get("mpvDemuxerMaxBytes"), "32MiB"))
    mpv_cache_back = str(pick("MPV_DEMUXER_MAX_BACK_BYTES", kiosk.get("mpvDemuxerMaxBackBytes"), "32MiB"))
    # Largest /get response the kiosk accepts for a still or an animated
    # clip. Stills are server-resized JPEGs well under this; the cap only
    # bites on a long animated clip, which would otherwise sit in RAM
    # (/tmp is tmpfs on an overlayroot Pi) twice over.
    max_media_bytes = int(pick("MAX_MEDIA_BYTES", kiosk.get("maxMediaBytes"), 64 * 1024 * 1024))
    # When on (default), advertise the screen's aspect ratio in slideshowConfig
    # so the server constrains the queue to matching-aspect posts (ratio:lo..hi).
    # Off drops the advert entirely, so every post is eligible regardless of
    # orientation — useful on a display whose aspect matches little of the
    # library, or when you'd rather crop than filter.
    ratio_filter = str(pick("RATIO_FILTER", kiosk.get("ratioFilter"), "1")).lower() in ("1", "true", "yes", "on")
    # Wallpaper mode composes each frame onto a width×height canvas server-side
    # (cover-crop when the aspect is close, fit-with-fill otherwise) so it always
    # fills the screen. Respect ratioFilter independently so disabling it lets
    # any aspect ratio through with wallpaper mode supplying the background fill.
    wallpaper = str(pick("WALLPAPER", kiosk.get("wallpaper"), "0")).lower() in ("1", "true", "yes", "on")
    mod_tags = kiosk.get("modTags") or []
    if env_tags := os.environ.get("MOD_TAGS"):
        mod_tags = [t.strip() for t in env_tags.split(",") if t.strip()]
    # Grab the keyboard/keypad at the kernel level (evdev) rather than via
    # X11 focus. On (default) the kiosk reads /dev/input directly so the
    # GPIO keypad and any USB keyboard keep reaching it even while mpv is on
    # screen — an embedded video window can still take X input focus, which
    # otherwise swallows every shortcut for the duration of the clip.
    grab_keyboard = str(pick("GRAB_KEYBOARD", kiosk.get("grabKeyboard"), "1")).lower() in ("1", "true", "yes", "on")

    if not access_token:
        log.error("ACCESS_TOKEN is required (top-level accessToken in "
                  "roboframe.config.json or ACCESS_TOKEN env var)")
        sys.exit(1)

    http_base = ws_url.replace("ws://", "http://").replace("wss://", "https://")
    if "/rpc/ws" in http_base:
        http_base = http_base.split("/rpc/ws", 1)[0]

    return {
        "ws_url": ws_url,
        "http_base": http_base,
        "access_token": access_token,
        "device_id": device_id,
        "interval": interval,
        "bright": bright,
        "lowmem": lowmem,
        "vcodec": vcodec,
        "hwdec": hwdec,
        "video_max_height": video_max_height,
        "mpv_cache_ahead": mpv_cache_ahead,
        "mpv_cache_back": mpv_cache_back,
        "max_media_bytes": max_media_bytes,
        "ratio_filter": ratio_filter,
        "wallpaper": wallpaper,
        "mod_tags": mod_tags,
        "grab_keyboard": grab_keyboard,
    }


# ---------- networking -----------------------------------------------------

class Connection:
    """Single-socket WebSocket client, runs recv loop on its own thread.

    `send` is thread-safe (websocket-client serializes sends internally for
    text frames; we also hold a lock to be safe across reconnects).
    """

    def __init__(self, cfg, on_message):
        self.cfg = cfg
        self.on_message = on_message
        self._ws = None
        self._lock = threading.Lock()
        self._halted = False
        self._connected = threading.Event()
        self._thread = threading.Thread(target=self._run, daemon=True)

    def start(self):
        self._thread.start()

    def stop(self):
        self._halted = True
        with self._lock:
            if self._ws:
                try:
                    self._ws.close()
                except Exception:
                    pass

    def send(self, obj):
        with self._lock:
            if not self._ws:
                return
            try:
                self._ws.send(json.dumps(obj))
            except Exception as e:
                log.warning("send failed: %s", e)

    def _run(self):
        attempt = 0
        while not self._halted:
            url = (self.cfg["ws_url"]
                   + ("&" if "?" in self.cfg["ws_url"] else "?")
                   + "token=" + urllib.parse.quote(self.cfg["access_token"]))
            try:
                log.info("connecting to %s", self.cfg["ws_url"])
                ws = websocket.WebSocket()
                ws.connect(url, timeout=10)
                # connect uses a 10s timeout; the recv loop must block
                # indefinitely so we don't false-positive on quiet periods
                # between playback frames.
                ws.settimeout(None)
                with self._lock:
                    self._ws = ws
                attempt = 0
                self._connected.set()
                self.on_message({"action": "_open"})
                while not self._halted:
                    frame = ws.recv()
                    if not frame:
                        break
                    try:
                        msg = json.loads(frame)
                    except Exception as e:
                        log.warning("bad frame: %s", e)
                        continue
                    self.on_message(msg)
            except websocket.WebSocketBadStatusException as e:
                # 401/403 from the upgrade — most often a token mismatch.
                log.error("ws upgrade rejected: %s", e)
                if "401" in str(e) or "403" in str(e):
                    log.error("token rejected — halting reconnect loop")
                    self._halted = True
                    break
            except Exception as e:
                log.warning("ws error: %s", e)
            finally:
                with self._lock:
                    self._ws = None
                self._connected.clear()
                self.on_message({"action": "_close"})
            if self._halted:
                break
            attempt += 1
            delay = min(0.5 * attempt, 5.0)
            log.info("reconnecting in %.1fs", delay)
            time.sleep(delay)


# ---------- image fetch ----------------------------------------------------

def video_max_seconds(cfg):
    """The most of one clip this kiosk plays: what /get is asked to trim to,
    and what slideshowConfig tells the server to dwell for at most."""
    if cfg["vcodec"] == "h264" and cfg["interval"] > 0:
        return math.ceil((cfg["interval"] / 1000) * 1.5)
    return None


def _read_capped(response, limit):
    """Read a streamed response body, refusing anything past `limit` bytes
    so a misbehaving server can't balloon the kiosk's memory."""
    buf = bytearray()
    for chunk in response.iter_content(chunk_size=256 * 1024):
        buf += chunk
        if len(buf) > limit:
            raise ValueError(f"response exceeds maxMediaBytes ({limit})")
    return bytes(buf)


class AnimatedClip:
    """A slideshow post the server delivered as mp4 rather than a still.

    Animated JXL posts are transcoded to H.264 by /get under convert/lowmem
    (see imagemirror/lib/videoTranscode.js). pygame can't blit video frames,
    so the clip is staged to a temp file on disk and the render path hands it
    to mpv exactly like a video post — no extra machinery, just a different
    source for the same slideshow-video player.
    """

    _dir = tempfile.gettempdir()

    def __init__(self, pid, path):
        self.id = pid
        self.path = path

    @classmethod
    def download(cls, pid, response, limit):
        """Stream the clip straight to its staging file — never whole in
        memory — and give up past `limit` bytes."""
        path = os.path.join(cls._dir, f"roboframe-anim-{pid}.mp4")
        size = 0
        try:
            with open(path, "wb") as f:
                for chunk in response.iter_content(chunk_size=256 * 1024):
                    size += len(chunk)
                    if size > limit:
                        raise ValueError(f"animated clip exceeds {limit} bytes")
                    f.write(chunk)
        except BaseException:
            try:
                os.unlink(path)
            except OSError:
                pass
            raise
        return cls(pid, path)

    def unlink(self):
        try:
            os.unlink(self.path)
        except OSError:
            pass


class Fetcher:
    """Bounded background image fetcher.

    Stores at most two decoded surfaces (current + one prefetch) — Pi 3 with
    1 GB RAM can't afford more. Decoding happens on the fetch thread and the
    result is handed to the main thread as a pre-scaled `pygame.Surface` so
    the render path has zero decode cost.
    """

    def __init__(self, cfg, screen_size):
        self.cfg = cfg
        self.screen_size = screen_size
        self.cache = {}                 # id -> pygame.Surface
        self.cache_lock = threading.Lock()
        self.in_flight = set()
        self.in_flight_lock = threading.Lock()
        self.q = queue.Queue()
        self.ready_q = queue.Queue()    # (id, surface_or_None)
        self.thread = threading.Thread(target=self._loop, daemon=True)
        self.thread.start()

    def request(self, post):
        if not post or not post.get("id"):
            return
        pid = post["id"]
        with self.cache_lock:
            if pid in self.cache:
                return
        with self.in_flight_lock:
            if pid in self.in_flight:
                return
            self.in_flight.add(pid)
        self.q.put(post)

    def get(self, pid):
        with self.cache_lock:
            return self.cache.get(pid)

    def keep_only(self, keep_ids):
        with self.cache_lock:
            for k in list(self.cache.keys()):
                if k not in keep_ids:
                    v = self.cache.pop(k)
                    if isinstance(v, AnimatedClip):
                        v.unlink()

    def _build_url(self, post):
        w, h = self.screen_size
        params = {
            "id": str(post["id"]),
            "convert": "1",
            "width": str(w),
            "height": str(h),
            "token": self.cfg["access_token"],
            # Tags the request so /history can group this display's images.
            "deviceId": self.cfg["device_id"],
        }
        if self.cfg["lowmem"]:
            params["lowmem"] = "1"
        if self.cfg["bright"]:
            params["bright"] = "1"
        if self.cfg.get("wallpaper"):
            params["wallpaper"] = "1"
        # An animated post answers here as an mp4: repeat a short one and trim
        # a long one to what this kiosk plays, as for a video post.
        max_seconds = video_max_seconds(self.cfg)
        if max_seconds:
            params["loopfor"] = params["vmaxsec"] = str(max_seconds)
        return f"{self.cfg['http_base']}/get?{urllib.parse.urlencode(params)}"

    def _loop(self):
        while True:
            post = self.q.get()
            pid = post["id"]
            result = None
            try:
                url = self._build_url(post)
                limit = self.cfg["max_media_bytes"]
                with SESSION.get(url, timeout=20, stream=True) as r:
                    r.raise_for_status()
                    ctype = (r.headers.get("Content-Type") or "").split(";")[0].strip().lower()
                    declared = int(r.headers.get("Content-Length") or 0)
                    if declared > limit:
                        raise ValueError(f"{declared} bytes exceeds maxMediaBytes ({limit})")
                    if ctype.startswith("video/"):
                        # An animated post — the server converts animated JXL
                        # to mp4 under convert/lowmem. Stage it for mpv; the
                        # render path plays it like any slideshow video.
                        result = AnimatedClip.download(pid, r, limit)
                        data = None
                    else:
                        data = _read_capped(r, limit)
                if data is not None:
                    img = Image.open(io.BytesIO(data))
                    img.load()
                    # The server's /get uses `fit: inside, withoutEnlargement:
                    # true`, so it returns the source unchanged when it's
                    # already smaller than the requested box. Fit-inside the
                    # screen ourselves — upscale small images, downscale large.
                    sw, sh = self.screen_size
                    scale = min(sw / img.width, sh / img.height)
                    if scale != 1.0:
                        new_size = (max(1, int(img.width * scale)),
                                    max(1, int(img.height * scale)))
                        img = img.resize(new_size, Image.LANCZOS)
                    if img.mode != "RGB":
                        img = img.convert("RGB")
                    result = pygame.image.fromstring(img.tobytes(), img.size, "RGB")
            except Exception as e:
                log.warning("fetch %s failed: %s", pid, e)
            finally:
                with self.in_flight_lock:
                    self.in_flight.discard(pid)
            if result is not None:
                with self.cache_lock:
                    self.cache[pid] = result
            self.ready_q.put((pid, result))


# ---------- keyboard capture ----------------------------------------------

class KeyboardGrabber(threading.Thread):
    """Read the keypad/keyboard straight from evdev, bypassing X11 focus.

    The kiosk is one fullscreen app, but when it plays a video the mpv
    window — even embedded via --wid — can take X input focus and swallow
    every keystroke until the clip ends. Reading /dev/input devices
    directly, and EVIOCGRAB'ing them for exclusive ownership, sidesteps
    focus entirely: the GPIO keypad's uinput events and any USB keyboard
    reach the kiosk no matter which window owns the X focus. Because the
    grab also hides these devices from X, there is no double-dispatch with
    the pygame KEYDOWN fallback — a grabbed device never reaches pygame.

    Emits (pygame_key, mods) tuples to `on_key` from its own thread; the
    caller marshals them onto the main loop. Never started when evdev is
    unavailable (e.g. a macOS dev box), where the pygame path takes over.
    """

    # evdev device names we never grab: the HDMI audio-jack presence node
    # and the HDMI-CEC pseudo-keyboard carry key bits but are neither the
    # keypad nor a real keyboard.
    SKIP_NAMES = ("hdmi", "cec", "video bus", "consumer control")
    RESCAN_SECONDS = 3.0

    def __init__(self, on_key):
        super().__init__(daemon=True, name="kbd-grab")
        self.on_key = on_key
        self._stop = threading.Event()
        self._devices = {}          # path -> evdev.InputDevice (grabbed)
        self._ctrl = set()          # currently-held ctrl ecodes
        self._code_map = self._build_code_map()
        self._ctrl_codes = {ecodes.KEY_LEFTCTRL, ecodes.KEY_RIGHTCTRL}

    @staticmethod
    def _build_code_map():
        e = ecodes
        m = {
            e.KEY_B: pygame.K_b, e.KEY_S: pygame.K_s, e.KEY_D: pygame.K_d,
            e.KEY_P: pygame.K_p, e.KEY_T: pygame.K_t, e.KEY_R: pygame.K_r,
            e.KEY_SPACE: pygame.K_SPACE, e.KEY_RIGHT: pygame.K_RIGHT,
            e.KEY_LEFT: pygame.K_LEFT, e.KEY_ESC: pygame.K_ESCAPE,
            e.KEY_ENTER: pygame.K_RETURN, e.KEY_KPENTER: pygame.K_RETURN,
        }
        # Both the number row and the numeric keypad map to the digit keys
        # (tag-list selection is 's' then a digit).
        for i in range(10):
            m[getattr(e, f"KEY_{i}")] = getattr(pygame, f"K_{i}")
            kp = getattr(e, f"KEY_KP{i}", None)
            if kp is not None:
                m[kp] = getattr(pygame, f"K_{i}")
        return m

    def stop(self):
        self._stop.set()

    def _keyboardish(self, dev, caps):
        name = (dev.name or "").lower()
        if any(s in name for s in self.SKIP_NAMES):
            return False
        keys = caps.get(ecodes.EV_KEY, [])
        return any(k in keys for k in (
            ecodes.KEY_SPACE, ecodes.KEY_ENTER, ecodes.KEY_ESC,
            ecodes.KEY_A, ecodes.KEY_B))

    def _rescan(self, sel):
        """Grab any newly-appeared keyboard device (handles hotplug)."""
        try:
            paths = evdev.list_devices()
        except Exception:
            return
        for path in paths:
            if path in self._devices:
                continue
            try:
                dev = evdev.InputDevice(path)
                if not self._keyboardish(dev, dev.capabilities()):
                    dev.close()
                    continue
                dev.grab()
            except Exception as ex:
                log.debug("keyboard: skip %s: %s", path, ex)
                continue
            self._devices[path] = dev
            sel.register(dev, selectors.EVENT_READ)
            log.info("keyboard: grabbed %s (%s)", path, dev.name)

    def _drop(self, dev, sel):
        try:
            sel.unregister(dev)
        except Exception:
            pass
        self._devices.pop(getattr(dev, "path", None), None)
        for fn in (dev.ungrab, dev.close):
            try:
                fn()
            except Exception:
                pass

    def _dispatch(self, ev):
        if ev.type != ecodes.EV_KEY:
            return
        code, val = ev.code, ev.value
        if code in self._ctrl_codes:
            if val == 1:
                self._ctrl.add(code)
            elif val == 0:
                self._ctrl.discard(code)
            return
        if val != 1:            # initial press only (ignore release/autorepeat)
            return
        key = self._code_map.get(code)
        if key is None:
            return
        self.on_key(key, pygame.KMOD_CTRL if self._ctrl else 0)

    def run(self):
        sel = selectors.DefaultSelector()
        last_scan = 0.0
        try:
            while not self._stop.is_set():
                now = time.monotonic()
                if now - last_scan >= self.RESCAN_SECONDS:
                    self._rescan(sel)
                    last_scan = now
                if not self._devices:
                    self._stop.wait(0.5)
                    continue
                for skey, _ in sel.select(timeout=1.0):
                    dev = skey.fileobj
                    try:
                        for ev in dev.read():
                            self._dispatch(ev)
                    except OSError:
                        # device unplugged — release and let rescan re-add
                        self._drop(dev, sel)
        finally:
            for dev in list(self._devices.values()):
                self._drop(dev, sel)
            sel.close()


# ---------- kiosk ----------------------------------------------------------

class Kiosk:
    def __init__(self, cfg):
        self.cfg = cfg
        # Selective init: skip the audio/mixer subsystems — we don't play
        # sound on the kiosk, and Pi 3's ALSA HDMI sink with no consumer
        # spams "snd_pcm_recover underrun" into stderr at ~10 Hz.
        pygame.display.init()
        pygame.font.init()
        pygame.mouse.set_visible(False)
        info = pygame.display.Info()
        self.size = (info.current_w, info.current_h)
        flags = pygame.FULLSCREEN | pygame.NOFRAME
        self.screen = pygame.display.set_mode(self.size, flags)
        pygame.display.set_caption("RoboFrame")
        self.screen.fill((0, 0, 0))
        pygame.display.flip()

        # X11 window id of our own window. Video mpv embeds INTO it (--wid)
        # rather than opening its own top-level window, so the video renders
        # inside our surface and can't be mis-stacked behind us. (Keyboard
        # input does NOT rely on this: an embedded child can still take X
        # input focus, so shortcuts come in through KeyboardGrabber, which
        # reads the devices below the window system.) None on non-X11 (KMS)
        # backends, where mpv falls back to its own window.
        try:
            self._wid = pygame.display.get_wm_info().get("window")
        except Exception:
            self._wid = None

        self.fetcher = Fetcher(cfg, self.size)
        self.conn = Connection(cfg, self._on_ws)
        self.frame_q = queue.Queue()     # inbound from ws thread

        # Keyboard/keypad input. When evdev is available and grab is enabled
        # the grabber owns the input devices and feeds (key, mods) here; the
        # main loop drains it exactly like pygame KEYDOWN. The pygame path
        # stays as the fallback for macOS dev boxes and un-grabbable devices.
        self.key_q = queue.Queue()
        self._kbd = None
        if cfg.get("grab_keyboard", True):
            if evdev is not None:
                self._kbd = KeyboardGrabber(
                    lambda k, m: self.key_q.put((k, m)))
            else:
                log.info("evdev unavailable; keyboard uses X focus "
                         "(shortcuts may not reach the kiosk during video)")

        # Overlay layer (pygame mirror of public/modules/toast.js,
        # public/modules/sensors.js, and the clock block in
        # public/modules/ui.js). `base_surface` is the last image blit; the
        # compositor draws base + clock + date + sensors + toasts each tick
        # whenever anything in the overlay layer changes.
        text_font = self._find_font([
            "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
            "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        ])
        self.clock_font = pygame.font.Font(text_font, 48) if text_font \
            else pygame.font.Font(None, 56)
        self.sensor_font = pygame.font.Font(text_font, 26) if text_font \
            else pygame.font.Font(None, 32)
        self.toast_font = pygame.font.Font(text_font, 22) if text_font \
            else pygame.font.Font(None, 28)
        # Color-emoji font for sensor icons. SDL_ttf 2.20+ (shipped with
        # SDL2 2.30+) renders bitmap-strike CBDT fonts; on older systems
        # the .render() call may produce empty surfaces, in which case we
        # silently fall back to ASCII prefixes.
        emoji_path = self._find_font([
            "/usr/share/fonts/truetype/noto/NotoColorEmoji.ttf",
        ])
        self.emoji_font = None
        if emoji_path:
            try:
                self.emoji_font = pygame.font.Font(emoji_path, 26)
            except Exception as e:
                log.warning("emoji font init failed: %s", e)
        self.toasts = []                 # list of (text_surface, expires_ts, thumb_surface_or_None)
        self.toasts_lock = threading.Lock()
        self.sensors = {}                # entity -> {name, value, stale}
        self.sensors_lock = threading.Lock()
        self.weather = None              # latest `weather` frame payload
        self.base_surface = None
        self._overlay_dirty = False
        self._last_clock_str = ""        # forces recomposite when the
                                         # displayed minute/second changes

        # Effect overlays (mirror of public/modules/effects.js). These take
        # precedence over the photo: while any is active, photo blitting and
        # the clock/sensors overlays are suppressed so the screen is wholly
        # the effect's. mpv is spawned out-of-process for video/audio because
        # software-decoding 1080p on Pi 3 in-process would never make it.
        self.video_proc = None
        self.video_kind = None           # "video" | "scene" while video_proc lives
        self.audio_proc = None
        self.text_overlay = None         # dict {bg, image_surf, text_surf} or None
        self.effect_lock = threading.Lock()
        self._mpv_ok = None              # shutil.which("mpv"), resolved once
        self._mpv_focus_args_cache = None  # probed once from --list-options

        # Slideshow video: a `playback.current` with a video ext plays
        # in its own fullscreen mpv (base layer, same tier as a photo — not
        # an effect). `slideshow_video` is {proc, id, ipc_path, gen} or None;
        # `gen` fences the async duration/imageReady worker against a newer
        # clip that superseded it.
        self.slideshow_video = None
        self._slideshow_gen = 0

        self.last_playback = None        # last full playback payload
        self.interval = cfg["interval"]  # dwell (ms); tracks playback.interval
        self.current_id = None           # what's actually on screen
        # `save_target` (id, kind) is what the SPACE key acts on. On an
        # automatic advance it lags `current_id` by 1.5s so a user pressing
        # save just as an image switches still targets the post they were
        # looking at — mirrors the web kiosk's state.currentPost being set
        # ~1s after crossfade start (slideshow.js finishLoad). A post the
        # user asked for (NEXT/PREVIOUS, block, reshuffle, tag list) promotes
        # immediately instead — see `_mark_nav_intent`. `kind` is one of "still" | "video" |
        # "animated" (a still image, a true video post, or an animated
        # source played as a clip) — it picks how the save toast fetches its
        # preview thumbnail.
        self.save_target = (None, "still")
        self._save_id_timer = None
        # How many of the next posts to land count as user-requested, and the
        # monotonic deadline that bounds them. Each press that changes the
        # post (NEXT/PREVIOUS, block, reshuffle, tag list) adds one, so SPACE
        # straight after hits the post now on screen rather than the one
        # navigated away from, however many presses came in quick succession.
        # Bounded so a request whose frame never arrives can't strip the grace
        # window off a later automatic advance.
        self._nav_intents = 0
        self._nav_intent_until = 0.0
        self.server_off = False          # server displayState=off
        self.force_off = False           # local 'p'-key toggle (panel off)
        self.is_primary_sync = False     # local displaySync claim state
        self.tag_lists_count = 0         # learned from tagLists frame
        self.awaiting_taglist = False    # 's' then digit: pick a tag list
        self.connected = False

        # Client-local "previous" navigation (LEFT arrow). `history` is a
        # chronological stack (newest last) of shown posts; `back_steps` is how
        # far back from newest we're currently viewing; while `suppress_until`
        # is in the future incoming playback frames are dropped so the peeked
        # post holds for one interval, then live playback resumes. The server
        # is never told to go back — renderers sharing this deviceId + sessionId
        # share one channel, so the hold is kept per client. Mirrors the web kiosk.
        self.history = []                # [{"id", "ext"}] chronological
        self.back_steps = 0
        self.suppress_until = 0.0        # monotonic; 0 = live
        self.nav_override = None         # {"id","ext"} shown via back-nav
        self._history_seeded = False

    # -- WS handlers (run on ws thread, push to main via queue) -------------

    def _on_ws(self, msg):
        self.frame_q.put(msg)

    def _send_slideshow_config(self):
        w, h = self.size
        # Advertise the raw aspect ratio (width/height); the server expands it
        # into its ratio:lo..hi query window. A "W:H" string never matched the
        # server's numeric parser and was silently ignored. `ratioFilter: false`
        # sends no ratio, leaving the queue unconstrained by aspect.
        ratio = round(w / h, 4) if (h and self.cfg.get("ratio_filter", True)) else None
        self.conn.send({
            "sessionId": KIOSK_SESSION_ID,
            "action": "slideshowConfig",
            "payload": {
                "deviceId": self.cfg["device_id"],
                "interval": self.cfg["interval"],
                "ratio": ratio,
                "width": w,
                "height": h,
                "bright": self.cfg["bright"],
                "convert": True,
                "lowmem": bool(self.cfg.get("lowmem", False)),
                "modTags": self.cfg["mod_tags"],
                "videoMaxSeconds": video_max_seconds(self.cfg),
            },
        })

    def _send_visibility(self, visible):
        # Home-location telemetry only (→ HA motion sensor). Does not drive
        # the slideshow anymore — see _send_present.
        self.conn.send({
            "action": "visibility",
            "payload": {"deviceId": self.cfg["device_id"], "visible": visible},
        })

    def _send_present(self, present):
        # Slideshow-control signal: whether this panel is live and showing.
        # While every display on the deviceId is absent the server dark-
        # advances one post and parks, so a wake shows a fresh frame.
        self.conn.send({
            "sessionId": KIOSK_SESSION_ID,
            "action": "present",
            "payload": {"deviceId": self.cfg["device_id"], "present": present},
        })

    def _send_image_ready(self, pid, duration_ms=None):
        payload = {"id": pid}
        # durationMs is video-only; the server dwells for max(interval,
        # durationMs) so a clip longer than the interval plays through.
        if duration_ms and duration_ms > 0:
            payload["durationMs"] = int(duration_ms)
        self.conn.send({
            "sessionId": KIOSK_SESSION_ID,
            "action": "imageReady",
            "payload": payload,
        })

    # -- main-thread frame dispatch -----------------------------------------

    def _process_ws(self, msg):
        action = msg.get("action")
        if action == "_videoRetry":
            # Posted by _slideshow_video_worker when mpv exited before
            # playing (the server's 503 for a busy transcoder, or a broken
            # stream). Respawn once, here on the main thread, if the clip is
            # still the one that failed.
            p = msg.get("payload") or {}
            sv = self.slideshow_video
            if sv and sv.get("gen") == p.get("gen") and sv.get("id") == p.get("id"):
                post = self._post_for(p["id"])
                src = sv.get("src")
                self._stop_slideshow_video(preserve_current=True)
                self._play_slideshow_video(post, src=src, attempt=1)
            return
        if action == "_open":
            log.info("ws open")
            self.connected = True
            self._send_slideshow_config()
            self._send_visibility(not self._is_off())
            self._send_present(not self._is_off())
            self.conn.send({"action": "getDisplayState",
                            "payload": {"target": self.cfg["device_id"]}})
            # Pre-populate the LEFT-arrow "previous" stack from the server's
            # rolling request log so stepping back works right after start.
            self._seed_history_from_server()
            return
        if action == "_close":
            log.info("ws close")
            self.connected = False
            return
        if action == "playback":
            self._apply_playback(msg.get("payload") or {})
        elif action == "displayState":
            p = msg.get("payload") or {}
            # Only act on frames that carry a panel `state`. A state-less
            # displayState (e.g. a stray visibility echo) must not toggle the
            # panel — treating a missing state as "on" would re-enable a
            # display PIR had turned off.
            if p.get("target") == self.cfg["device_id"] and "state" in p:
                off = p.get("state") == "off" or p.get("state") is False
                # Resync on every "on" report, not just a detected off->on
                # transition: server_off starts False (assume-on) at boot,
                # so a device that's already "on" when we first connect
                # would otherwise never hit the wake path in
                # _resolve_visibility and could stay latched onto whatever
                # (possibly stale) size we captured at startup.
                if not off:
                    self._resync_screen_size()
                self._set_server_off(off)
        elif action == "refresh":
            log.info("refresh — re-exec")
            os.execv(sys.executable, [sys.executable, *sys.argv])
        elif action == "tagLists":
            p = msg.get("payload")
            if isinstance(p, list):
                self.tag_lists_count = len(p)
        elif action == "update":
            self._on_sensor_update(msg.get("payload") or {})
        elif action == "weather":
            self.weather = msg.get("payload") or None
            self._overlay_dirty = True
        elif action == "playVideo":
            url = (msg.get("payload") or {}).get("url")
            if url:
                self._play_video(url)
        elif action == "stopVideo":
            self._stop_video()
        elif action == "playScene":
            rtsp = (msg.get("payload") or {}).get("rtsp")
            if rtsp:
                self._play_scene(rtsp)
        elif action == "stopScene":
            self._stop_scene()
        elif action == "playAudio":
            p = msg.get("payload") or {}
            url = p.get("url")
            if url:
                self._play_audio(url, p.get("volume"))
        elif action == "stopAudio":
            self._stop_audio()
        elif action == "showText":
            p = msg.get("payload") or {}
            self._show_text(p.get("text", ""), p.get("bgColorHex") or "#000000",
                            p.get("imageUrl") or "")
        elif action == "dismissText":
            self._dismiss_text()
        elif action in ("displayDisconnect",
                        "setBrightness", "setSuppress",
                        "setWebcam", "mjpgstreaming", "pong"):
            # Driven by node-display or not applicable to a render-only client.
            pass

    def _apply_playback(self, payload):
        if not payload:
            return
        # Holding a "previous" view: drop server frames until the hold expires,
        # then resume live playback from the next frame.
        if self.suppress_until:
            if time.monotonic() < self.suppress_until:
                return
            self.suppress_until = 0.0
            self.back_steps = 0
            self.nav_override = None
        self.last_playback = payload
        iv = payload.get("interval")
        if isinstance(iv, (int, float)) and iv > 0:
            self.interval = iv
        cur = payload.get("current") or {}
        self._record_history(cur)
        upcoming = payload.get("upcoming") or ([payload["next"]] if payload.get("next") else [])
        up0 = upcoming[0] if upcoming else None

        cur_video = self._is_video(cur)

        # Bounded keep set for the image fetcher: images only. Videos stream
        # from /get straight into mpv and are never decoded into the cache.
        keep = set()
        if cur.get("id") and not cur_video:
            keep.add(cur["id"])
        if up0 and up0.get("id") and not self._is_video(up0):
            keep.add(up0["id"])
        self.fetcher.keep_only(keep)

        if self._is_off():
            self._stop_slideshow_video()
            return  # don't pull binaries while the panel is dark

        if cur_video:
            self._play_slideshow_video(cur)
        else:
            # A photo (or nothing) is current — tear down any playing video so
            # mpv stops covering the framebuffer, then fetch the image. An
            # animated post that's already playing as a clip (same id) stays
            # put: a stateless re-broadcast of the current frame must not
            # restart it. Whether the fetched post turns out to be a still or
            # an animated clip is only known once the bytes arrive.
            if not (self.slideshow_video
                    and self.slideshow_video.get("id") == cur.get("id")):
                self._stop_slideshow_video()
            if cur.get("id"):
                self.fetcher.request(cur)

        # Prefetch the next image only; videos aren't prefetched (a ~100MB
        # clip pulled just to be cut off mid-loop is pure waste).
        if up0 and up0.get("id") and not self._is_video(up0):
            self.fetcher.request(up0)

    # -- previous-image history --------------------------------------------

    def _record_history(self, cur):
        if not cur or not cur.get("id"):
            return
        if self.history and self.history[-1]["id"] == cur["id"]:
            return  # dedup consecutive
        self.history.append({"id": cur["id"], "ext": cur.get("ext")})
        if len(self.history) > HISTORY_MAX:
            self.history.pop(0)

    def _show_previous(self):
        idx = len(self.history) - 1 - (self.back_steps + 1)
        if idx < 0:
            self.toast("No earlier image")
            self._seed_history_from_server()  # fill the stack for a later press
            return
        self.back_steps += 1
        post = self.history[idx]
        hold_s = max(2.0, (self.interval or 15000) / 1000.0)
        self.suppress_until = time.monotonic() + hold_s
        self.nav_override = post
        self.toast("Previous")
        if self._is_off():
            return
        self._mark_nav_intent()
        if self._is_video(post):
            self._play_slideshow_video(post)
        else:
            self._stop_slideshow_video()
            self.fetcher.request(post)
            s = self.fetcher.get(post["id"])
            if s is not None:
                self._present(post["id"], s)

    def _seed_history_from_server(self):
        # One-shot pre-population of the previous stack from the server's
        # rolling request log (/history.json), so stepping back works right
        # after start. Runs off-thread; best-effort.
        if self._history_seeded:
            return
        self._history_seeded = True
        threading.Thread(target=self._seed_history_worker, daemon=True).start()

    def _seed_history_worker(self):
        try:
            r = SESSION.get(f"{self.cfg['http_base']}/history.json",
                            params={"token": self.cfg["access_token"]},
                            timeout=10)
            r.raise_for_status()
            lst = (r.json() or {}).get("history") or []
        except Exception as e:
            log.warning("history seed failed: %s", e)
            self._history_seeded = False
            return
        # newest-first → chronological (newest last); locals stay newest.
        seed = [{"id": e["id"], "ext": e.get("ext")}
                for e in reversed(lst) if e.get("id")]
        local_ids = {h["id"] for h in self.history}
        merged = [e for e in seed if e["id"] not in local_ids] + self.history
        self.history = merged[-HISTORY_MAX:]

    # -- toasts -------------------------------------------------------------

    TOAST_DURATION = 3.0
    TOAST_MAX = 5

    def toast(self, text, thumb=None):
        """Queue a 3-second banner, optionally with a small preview image
        (e.g. the save-confirmation thumbnail). Safe to call from any
        thread."""
        log.info("toast: %s", text)
        try:
            surf = self.toast_font.render(text, True, (255, 255, 255))
        except Exception as e:
            log.warning("toast render failed: %s", e)
            return
        with self.toasts_lock:
            self.toasts.append((surf, time.monotonic() + self.TOAST_DURATION, thumb))
            if len(self.toasts) > self.TOAST_MAX:
                self.toasts = self.toasts[-self.TOAST_MAX:]
            self._overlay_dirty = True

    # -- sensors (Home Assistant `update` frames) ---------------------------

    # Emoji for the kind of reading: HA's device_class, else a unit only one
    # kind of sensor uses. A bare % says nothing (humidity, battery, ...), so
    # it never picks one. Mirrors public/modules/sensors.js. The mixed-font
    # compositor paints these glyphs via NotoColorEmoji.
    CLASS_EMOJI = {
        "temperature": "🌡️",
        "humidity": "💧",
        "pressure": "🌬️",
        "atmospheric_pressure": "🌬️",
    }
    UNIT_EMOJI = {
        "°C": "🌡️", "°F": "🌡️", "K": "🌡️",
        "hPa": "🌬️", "mbar": "🌬️", "kPa": "🌬️", "inHg": "🌬️", "mmHg": "🌬️",
    }

    @classmethod
    def sensor_emoji(cls, device_class, unit):
        if device_class:
            return cls.CLASS_EMOJI.get(device_class, "")
        return cls.UNIT_EMOJI.get(unit, "")

    def _on_sensor_update(self, payload):
        entity = payload.get("entity")
        attrs = payload.get("attributes") or {}
        name = attrs.get("friendly_name")
        if not entity or not name:
            return
        unit = attrs.get("unit_of_measurement") or ""
        state = payload.get("state")
        stale = state == "unavailable" or unit == "unavailable"
        emoji = self.sensor_emoji(attrs.get("device_class"), unit)
        display_name = f"{name} {emoji}" if emoji else name
        with self.sensors_lock:
            prev = self.sensors.get(entity, {})
            if stale:
                last = prev.get("value") or "N/A"
                self.sensors[entity] = {"name": display_name, "value": last,
                                        "sort": name, "stale": True}
            else:
                self.sensors[entity] = {"name": display_name,
                                        "value": f"{state}{unit}",
                                        "sort": name, "stale": False}
        self._overlay_dirty = True

    # -- weather widget (`weather` frames) ----------------------------------

    WEATHER_EMOJI = {
        "sunny": "☀️", "clear-night": "🌙", "partlycloudy": "⛅", "cloudy": "☁️",
        "fog": "🌫️", "rainy": "🌦️", "pouring": "🌧️", "snowy": "🌨️",
        "snowy-rainy": "🌨️", "hail": "🌨️", "lightning": "🌩️",
        "lightning-rainy": "⛈️", "windy": "💨", "windy-variant": "💨",
        "exceptional": "⚠️",
    }

    @staticmethod
    def _weather_degrees(value, unit=""):
        if not isinstance(value, (int, float)) or isinstance(value, bool):
            return "—"
        return f"{int(round(value))}{unit}"

    @classmethod
    def weather_lines(cls, payload, cells=5):
        """Text lines for the weather box: conditions, feels-like, and a
        strip of the next hours (days when there is no hourly forecast).
        Mirrors public/modules/weather.js and swift-kiosk's weatherLines.
        """
        if not payload or not payload.get("available", True):
            return ["❗ Weather unavailable"]
        condition = payload.get("condition") or "unknown"
        unit = (payload.get("units") or {}).get("temperature") or ""
        title = "Partly cloudy" if condition == "partlycloudy" \
            else condition.replace("-", " ").capitalize()
        emoji = cls.WEATHER_EMOJI.get(condition, "🌡️")
        lines = [f"{emoji} {cls._weather_degrees(payload.get('temperature'), unit)}  {title}"]
        if payload.get("apparentTemperature") is not None:
            lines.append("Feels like "
                         + cls._weather_degrees(payload.get("apparentTemperature"), unit))
        forecast = payload.get("forecast") or {}
        hourly = bool(forecast.get("hourly"))
        rows = (forecast.get("hourly") if hourly else forecast.get("daily")) or []
        parts = []
        for row in rows[:cells]:
            try:
                when = datetime.datetime.fromisoformat(
                    str(row.get("datetime")).replace("Z", "+00:00")).astimezone()
            except ValueError:
                continue
            label = when.strftime("%Hh") if hourly else when.strftime("%a")
            part = (f"{label} {cls.WEATHER_EMOJI.get(row.get('condition'), '🌡️')} "
                    f"{cls._weather_degrees(row.get('temperature'), '°')}")
            chance = row.get("precipitationProbability")
            if isinstance(chance, (int, float)) and chance >= 20:
                part += f" {int(round(chance))}%"
            parts.append(part)
        if parts:
            lines.append("   ".join(parts))
        return lines

    # -- mixed-font (text + color emoji) rendering --------------------------

    @staticmethod
    def _find_font(candidates):
        for p in candidates:
            if os.path.exists(p):
                return p
        return None

    @staticmethod
    def _is_emoji(cp):
        # Coarse but covers the standard sensor symbols (🌡️ 💧 🌬️ ❗, etc.):
        # all Misc Symbols & Dingbats, plus the Supplementary Multilingual
        # Plane emoji blocks. VS-16 and ZWJ are treated as part of the
        # surrounding emoji cluster.
        return (
            (0x2600 <= cp <= 0x27BF)
            or (0x1F000 <= cp <= 0x1FAFF)
            or cp == 0xFE0F
            or cp == 0x200D
        )

    def _render_mixed(self, text, font, color):
        """Render `text` with `font`, switching to emoji_font for emoji
        codepoints. Returns a single horizontal surface.
        """
        if not text:
            return font.render("", True, color)
        # Split into runs of consecutive same-kind characters.
        runs = []
        cur, cur_emoji = [], None
        for ch in text:
            is_e = self._is_emoji(ord(ch))
            if cur_emoji is None or is_e == cur_emoji:
                cur.append(ch)
                cur_emoji = is_e
            else:
                runs.append((''.join(cur), cur_emoji))
                cur, cur_emoji = [ch], is_e
        if cur:
            runs.append((''.join(cur), cur_emoji))

        line_h = font.get_linesize()
        rendered = []
        for s, is_e in runs:
            use_font = self.emoji_font if (is_e and self.emoji_font) else font
            try:
                surf = use_font.render(s, True, color)
            except Exception:
                surf = font.render(s, True, color)
            # NotoColorEmoji renders at its native strike size (~109px) on
            # some SDL_ttf builds — scale to match the text line height.
            if is_e and self.emoji_font and surf.get_height() > line_h * 1.4:
                scale = line_h / surf.get_height()
                surf = pygame.transform.smoothscale(
                    surf, (max(1, int(surf.get_width() * scale)), line_h)
                )
            rendered.append(surf)

        total_w = sum(s.get_width() for s in rendered)
        total_h = max(s.get_height() for s in rendered) if rendered else line_h
        out = pygame.Surface((max(1, total_w), max(1, total_h)), pygame.SRCALPHA)
        x = 0
        for s in rendered:
            # vertical-center each run on the line
            y = (total_h - s.get_height()) // 2
            out.blit(s, (x, y))
            x += s.get_width()
        return out

    # -- compositor ---------------------------------------------------------

    @staticmethod
    def _box_surface(lines, right_align=False):
        """Render lines into a translucent black box surface. Standalone so
        the same box can be blitted by the pygame compositor or shipped to a
        playing mpv as an overlay-add bitmap.
        """
        if not lines:
            return None
        pad_x, pad_y, gap = 14, 10, 4
        widths = [s.get_width() for s in lines]
        heights = [s.get_height() for s in lines]
        box_w = max(widths) + 2 * pad_x
        box_h = sum(heights) + (len(lines) - 1) * gap + 2 * pad_y
        box = pygame.Surface((box_w, box_h), pygame.SRCALPHA)
        # roughly matches rgba(0,0,0,0.7) from the web kiosk
        box.fill((0, 0, 0, 178))
        cy = pad_y
        for surf, w in zip(lines, widths):
            # right-align inside the box (matches sensors CSS)
            cx = box_w - pad_x - w if right_align else pad_x
            box.blit(surf, (cx, cy))
            cy += surf.get_height() + gap
        return box

    def _box_pos(self, size, anchor, margin=30):
        """Screen position for a box of `size` at anchor bl/br/tr/tl."""
        sw, sh = self.size
        w, h = size
        if anchor == "bl":
            return margin, sh - h - margin
        if anchor == "br":
            return sw - w - margin, sh - h - margin
        if anchor == "tr":
            return sw - w - margin, margin
        return margin, margin  # tl

    def _draw_box(self, lines, anchor):
        """Render lines into a translucent black box and blit at the given
        screen anchor. `anchor` is one of bl, br, tr, tl with a margin.
        """
        box = self._box_surface(lines, right_align=(anchor == "tr"))
        if box is None:
            return None
        x, y = self._box_pos(box.get_size(), anchor)
        self.screen.blit(box, (x, y))
        return (x, y, *box.get_size())

    # -- effects: video / audio / text --------------------------------------

    def _effect_active(self):
        """True iff a video or text effect is occupying the screen.
        Audio plays in the background and doesn't suppress photo rendering.
        """
        return self.video_proc is not None or self.text_overlay is not None

    def _video_on_screen(self):
        """True iff a live mpv window (effect or slideshow) owns the
        framebuffer, so the pygame compositor must not fight it for the
        screen. A slideshow entry with `proc is None` (mpv missing) doesn't
        cover anything, so the compositor still paints black + clock. A
        Popen handle outlives its process, so poll() — a crashed mpv must
        not park the compositor on a frozen frame until the next playback.
        """
        if self.video_proc is not None:
            return True
        sv = self.slideshow_video
        proc = sv.get("proc") if sv else None
        return proc is not None and proc.poll() is None

    def _have_mpv(self):
        if self._mpv_ok is None:
            self._mpv_ok = shutil.which("mpv") is not None
        return self._mpv_ok

    @staticmethod
    def _is_video(post):
        return bool(post) and str(post.get("ext") or "").lower() in VIDEO_EXTS

    # -- slideshow video (a `playback.current` with a video ext) ------------

    def _build_video_url(self, post):
        # /get streams videos straight from disk with Range support; convert/
        # width/height/lowmem are ignored server-side for video, so omit them.
        # `vcodec` asks for the hardware-decodable H.264 variant (the server
        # transcodes on demand and falls back to raw when it can't); `vmaxh`
        # caps its height so a Pi-class decoder isn't handed 1080p it can't
        # sustain.
        params = {
            "id": str(post["id"]),
            "token": self.cfg["access_token"],
            "deviceId": self.cfg["device_id"],
        }
        if self.cfg["vcodec"]:
            params["vcodec"] = self.cfg["vcodec"]
            params["vmaxh"] = str(self.cfg["video_max_height"])
            max_seconds = video_max_seconds(self.cfg)
            if max_seconds:
                params["vmaxsec"] = str(max_seconds)
        return f"{self.cfg['http_base']}/get?{urllib.parse.urlencode(params)}"

    def _spawn_mpv_slideshow(self, url, ipc_path):
        # Muted (like the web kiosk's <video muted>), no OSC/input, terminal-
        # quiet. --loop-file=inf loops from the start so a short clip repeats
        # with no gap; the worker flips it to `no` once it learns the clip is
        # longer than the dwell. --keep-open=yes holds the last frame instead
        # of exiting so a played-once clip stays on screen until we advance.
        # --input-ipc-server exposes a socket for the duration query.
        cmd = [
            "mpv", "--fs", "--no-osc", "--no-input-default-bindings",
            "--no-input-terminal", "--no-terminal", "--really-quiet",
            "--no-audio", "--keep-open=yes", "--loop-file=inf",
            *self._mpv_wid_args(), *self._mpv_focus_args(), *self._mpv_hwdec_args(),
            *self._mpv_cache_args(),
            f"--input-ipc-server={ipc_path}", url,
        ]
        return subprocess.Popen(cmd, stdin=subprocess.DEVNULL,
                                stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL)

    def _mpv_cache_args(self):
        # Bound mpv's demuxer cache (see load_config): its defaults would let
        # one long clip take ~200 MB of a 1 GB board.
        return [f"--demuxer-max-bytes={self.cfg['mpv_cache_ahead']}",
                f"--demuxer-max-back-bytes={self.cfg['mpv_cache_back']}"]

    def _mpv_hwdec_args(self):
        # mpv falls back to software decode on its own if the requested
        # hwdec fails to initialize, so passing a wrong value degrades
        # gracefully rather than breaking playback.
        hw = (self.cfg.get("hwdec") or "").strip()
        return [f"--hwdec={hw}"] if hw and hw.lower() != "no" else []

    def _mpv_focus_args(self):
        # Ask mpv not to take X input focus when its window maps. mpv is
        # driven entirely over IPC and needs no keyboard, so there's no
        # reason for it to steal focus from the desktop. This is now only
        # tidiness — keyboard shortcuts reach the kiosk through
        # KeyboardGrabber regardless of focus — but a stray focus grab can
        # still confuse other X clients, so keep it off. The option spelling
        # changed across mpv releases (--focus-on-open=no, then
        # --focus-on=never, with the old name removed in 0.40), so probe the
        # installed build once instead of hardcoding either and failing mpv
        # startup outright — an unknown option is a fatal error, not a
        # warning.
        if self._mpv_focus_args_cache is None:
            args = []
            try:
                out = subprocess.run(
                    ["mpv", "--no-config", "--list-options"],
                    capture_output=True, text=True, timeout=10).stdout
                for line in out.splitlines():
                    opt = line.strip()
                    if opt.startswith("--focus-on ") and "removed" not in opt:
                        args = ["--focus-on=never"]
                        break
                    if opt.startswith("--focus-on-open") and "removed" not in opt:
                        args = ["--focus-on-open=no"]
                        break
            except (OSError, subprocess.SubprocessError):
                pass
            self._mpv_focus_args_cache = args
            if not args:
                log.warning("mpv has no focus-on option — keyboard input "
                            "will go to mpv while a video plays")
        return self._mpv_focus_args_cache

    def _mpv_wid_args(self):
        # Embed video in our own window (see __init__) so it renders inside
        # our surface and stays correctly stacked. Empty on the KMS fallback,
        # where mpv opens its own window.
        return [f"--wid={self._wid}"] if getattr(self, "_wid", None) else []

    def _play_slideshow_video(self, post, src=None, attempt=0):
        # `src`, when given, is a local file path (an animated post staged as
        # mp4) played instead of the streamed /get URL. Everything else — the
        # generation fencing, duration probe, overlay socket, teardown — is
        # identical to a video post.
        pid = post.get("id")
        if not pid:
            return
        if self.slideshow_video and self.slideshow_video.get("id") == pid:
            return  # already showing this clip
        if self._effect_active():
            # An effect owns the screen; don't spawn mpv behind/over it.
            # _maybe_restore_video_base re-applies from last_playback once
            # the effect clears.
            return
        # Keep current_id/save_target pointed at the outgoing clip (still the
        # thing actually on screen) until the new one is confirmed playing
        # below — preserve_current stops the teardown from blanking it out
        # for the whole load window.
        self._stop_slideshow_video(preserve_current=True)
        self._slideshow_gen += 1
        gen = self._slideshow_gen
        self.base_surface = None
        # Every call site other than _present's AnimatedClip path (`src`)
        # already gates on _is_video, so a non-video ext here always means
        # an animated source played as a clip, not a true video post.
        save_kind = "video" if self._is_video(post) else "animated"

        if not self._have_mpv():
            log.warning("mpv not installed — slideshow video %s can't play", pid)
            # Record it so _maybe_restore_video_base doesn't respawn every
            # tick, and report ready so the channel advances instead of
            # riding the readiness timeout on a frame we can't render.
            self.slideshow_video = {"proc": None, "id": pid,
                                    "ipc_path": None, "gen": gen}
            self.current_id = pid
            self._roll_save_id(pid, kind=save_kind)
            if self.connected:
                self._send_image_ready(pid)
            return

        url = src if src else self._build_video_url(post)
        ipc_path = os.path.join(tempfile.gettempdir(),
                                f"roboframe-mpv-{os.getpid()}-{gen}.sock")
        try:
            os.unlink(ipc_path)
        except OSError:
            pass
        proc = self._spawn_mpv_slideshow(url, ipc_path)
        self.slideshow_video = {"proc": proc, "id": pid, "src": src,
                                "ipc_path": ipc_path, "gen": gen}
        log.info("slideshow video %s%s", pid, " (retry)" if attempt else "")
        # The server carries the indexed clip length in the playback frame.
        # Prefer it: the live-transcoded H.264 arrives as a header-less
        # fragmented MP4, so querying mpv for `duration` would poll for the
        # whole timeout and still see 0, and the clip would advance at the
        # image interval mid-playback.
        known_dur = int(post.get("durationMs") or 0)
        threading.Thread(target=self._slideshow_video_worker,
                         args=(proc, ipc_path, pid, gen, known_dur, save_kind, attempt),
                         daemon=True).start()

    def _stop_slideshow_video(self, preserve_current=False):
        sv = self.slideshow_video
        self.slideshow_video = None
        if not sv:
            return
        if sv.get("sock") is not None:
            try:
                sv["sock"].close()
            except OSError:
                pass
        proc = sv.get("proc")
        if proc is not None:
            try:
                proc.terminate()
                try:
                    proc.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    # Reap after SIGKILL so a wedged mpv doesn't linger as a
                    # live process — two 1080p decoders OOM a 1 GB Pi.
                    try:
                        proc.wait(timeout=2)
                    except Exception:
                        pass
            except Exception:
                pass
        if sv.get("ipc_path"):
            try:
                os.unlink(sv["ipc_path"])
            except OSError:
                pass
        self._cleanup_overlay_files()
        if not preserve_current and self.current_id == sv.get("id"):
            self.current_id = None

    def _slideshow_video_worker(self, proc, ipc_path, pid, gen, known_dur_ms=0,
                                save_kind="video", attempt=0):
        """Off-thread: connect mpv's IPC socket, wait for it to actually be
        rendering the clip (not merely spawned), learn the clip length (from
        the server-supplied duration when present, else by querying mpv), set
        the loop policy, then report imageReady{id, durationMs} and promote
        current_id/save_target to this clip. Fenced on `gen` so a superseded
        clip's late report can't fire. The socket is then handed to the main
        loop, which uses it to ship the clock/sensors overlay layer into mpv
        (overlay-add) for as long as the clip plays.

        current_id/save_target deliberately promote here rather than at spawn
        time (kiosk.py _play_slideshow_video): a cold transcode or a slow
        buffer can take several seconds between "mpv was told to start" and
        "a frame is actually visible," and SAVE/block pressed in that window
        must still target the previous (still on-screen) post.
        """
        duration_ms = int(known_dur_ms) if known_dur_ms and known_dur_ms > 0 else 0
        sock = None
        playing = False
        try:
            sock = self._mpv_connect(ipc_path, proc, timeout=5)
            if sock is not None:
                playing = self._mpv_wait_playing(sock, timeout=8)
                if playing:
                    self._log_video_stream(sock, pid)
                elif proc.poll() is None:
                    log.warning("mpv never reported a playback position for "
                               "%s within timeout; promoting anyway", pid)
                # Only fall back to demuxing mpv when the server didn't tell us
                # the length (older server, or a library that indexed 0).
                if not duration_ms:
                    dur = self._mpv_get_duration(sock, timeout=5)
                    if dur and dur > 0:
                        duration_ms = int(round(dur * 1000))
                # Play a clip longer than the dwell exactly once (then
                # hold its last frame via keep-open); shorter clips keep
                # looping. Looping a long clip would flash its opening
                # frame just before the advance.
                if duration_ms and duration_ms > self.interval:
                    self._mpv_command(sock, ["set_property", "loop-file", "no"])
        except Exception as e:
            log.warning("mpv ipc failed for %s: %s", pid, e)
            if sock is not None:
                try:
                    sock.close()
                except OSError:
                    pass
                sock = None
        if not playing and proc.poll() is not None:
            # mpv exited without showing a frame: the server refused the
            # transcode (503 while its encoders are busy) or the stream is
            # broken. Retry once shortly after, then move the channel on
            # rather than dwelling a whole clip length on a blank screen.
            if sock is not None:
                sock.close()
            sv = self.slideshow_video
            if not sv or sv.get("gen") != gen:
                return
            if attempt == 0:
                log.warning("slideshow video %s failed to start (mpv exit %s); "
                            "retrying", pid, proc.returncode)
                time.sleep(3)
                self.frame_q.put({"action": "_videoRetry",
                                  "payload": {"id": pid, "gen": gen}})
            else:
                log.warning("slideshow video %s failed to start again; skipping", pid)
                if self.connected and not self._is_off():
                    self.conn.send({"sessionId": KIOSK_SESSION_ID, "action": "requestNext"})
            return
        # Hand the socket to the overlay pusher iff this clip is still
        # current; the worker never touches it again after this point.
        sv = self.slideshow_video
        if sock is not None:
            if sv and sv.get("gen") == gen:
                sock.settimeout(0.5)
                sv["sock"] = sock
                self._overlay_dirty = True  # push overlays on the next tick
            else:
                sock.close()
        # Only promote/report if this clip is still the current one — a
        # superseded clip's late arrival must not clobber whatever's playing
        # now.
        if sv and sv.get("gen") == gen:
            self.current_id = pid
            self._roll_save_id(pid, kind=save_kind)
            if self.connected and not self._is_off():
                self._send_image_ready(pid, duration_ms)

    # -- mpv JSON IPC (unix socket) -----------------------------------------

    @staticmethod
    def _mpv_connect(ipc_path, proc, timeout):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if proc.poll() is not None:
                return None  # mpv exited before the socket came up
            try:
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.settimeout(2)
                s.connect(ipc_path)
                return s
            except (FileNotFoundError, ConnectionRefusedError, OSError):
                time.sleep(0.1)
        return None

    @staticmethod
    def _mpv_command(sock, command):
        """Send one command and return its reply dict (the line carrying an
        `error` field), skipping the async `event` lines mpv interleaves.
        """
        sock.sendall((json.dumps({"command": command}) + "\n").encode())
        buf = b""
        deadline = time.monotonic() + 2
        while time.monotonic() < deadline:
            try:
                chunk = sock.recv(4096)
            except socket.timeout:
                break
            if not chunk:
                break
            buf += chunk
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                if not line.strip():
                    continue
                try:
                    obj = json.loads(line)
                except ValueError:
                    continue
                if "error" in obj:  # command reply (events lack `error`)
                    return obj
        return None

    def _mpv_wait_playing(self, sock, timeout):
        """Poll until mpv reports a real playback position — i.e. it has
        decoded and is showing a frame, not just opened the file — or give
        up after `timeout`s (a stalled/never-starting stream; imageReady
        still fires afterwards so the channel doesn't wedge on the
        readiness barrier). `time-pos` stays null while mpv is still
        opening/buffering and becomes a number once playback has begun.
        """
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            reply = self._mpv_command(sock, ["get_property", "time-pos"])
            if (reply and reply.get("error") == "success"
                    and isinstance(reply.get("data"), (int, float))):
                return True
            time.sleep(0.1)
        return False

    def _log_video_stream(self, sock, pid):
        # One line per clip naming what the decoder actually got, so a
        # stall or OOM in the journal can be tied to a codec/resolution
        # and to whether the hardware decoder took it.
        props = {}
        for name in ("video-codec", "width", "height", "container-fps", "hwdec-current"):
            reply = self._mpv_command(sock, ["get_property", name])
            props[name] = reply.get("data") if reply and reply.get("error") == "success" else None
        fps = props["container-fps"]
        log.info("video %s playing codec=%s %sx%s fps=%s hwdec=%s", pid,
                 props["video-codec"], props["width"], props["height"],
                 round(fps, 2) if isinstance(fps, (int, float)) else fps,
                 props["hwdec-current"] or "no")

    def _mpv_get_duration(self, sock, timeout):
        # `duration` is unknown until mpv has demuxed the file, so poll.
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            reply = self._mpv_command(sock, ["get_property", "duration"])
            if reply and reply.get("error") == "success":
                d = reply.get("data")
                if isinstance(d, (int, float)) and d > 0:
                    return float(d)
            time.sleep(0.2)
        return 0

    # -- mpv OSD overlays (clock/sensors/toasts over a slideshow video) -----
    # A slideshow video is base-layer content, so the overlay boxes must stay
    # visible on top of it — but mpv owns the screen while it plays. Instead
    # of fighting it with pygame flips, the same box surfaces are shipped
    # into mpv as premultiplied-BGRA OSD bitmaps over the clip's IPC socket
    # (`overlay-add`); mpv composites them on the GPU. Bitmaps travel via
    # files in /dev/shm; one overlay id per box, re-sent only when its
    # content changes (the clock box once a second, the rest on change).
    # Effect videos (playVideo) deliberately get no overlays — an effect
    # covers the whole screen, matching the web kiosk's stacking.

    MPV_OV_CLOCK, MPV_OV_DATE, MPV_OV_SENSORS, MPV_OV_TOASTS, MPV_OV_WEATHER = 0, 1, 2, 3, 4
    MPV_OV_SLOTS = (0, 1, 2, 3, 4)

    @staticmethod
    def _overlay_path(slot):
        base = "/dev/shm" if os.path.isdir("/dev/shm") else tempfile.gettempdir()
        return os.path.join(base, f"roboframe-ov-{os.getpid()}-{slot}.bgra")

    def _cleanup_overlay_files(self):
        for slot in self.MPV_OV_SLOTS:
            try:
                os.unlink(self._overlay_path(slot))
            except OSError:
                pass

    @staticmethod
    def _mpv_send(sock, command):
        """Fire-and-forget IPC command; replies are drained separately so
        the main loop never blocks on mpv.
        """
        sock.sendall((json.dumps({"command": command}) + "\n").encode())

    @staticmethod
    def _mpv_drain(sock):
        try:
            sock.setblocking(False)
            while sock.recv(4096):
                pass
        except (BlockingIOError, InterruptedError):
            pass
        finally:
            sock.settimeout(0.5)

    def _toast_stack_surface(self, active_toasts):
        """Render the toast stack into one surface, boxes right-aligned,
        mirroring the pygame compositor's top-right stagger.
        """
        gap, pad_x, pad_y, thumb_gap = 6, 10, 6, 8
        boxes = []
        for surf, _, thumb in active_toasts:
            w, h = surf.get_size()
            tw, th = thumb.get_size() if thumb is not None else (0, 0)
            tg = thumb_gap if thumb is not None else 0
            box_w = tw + tg + w + 2 * pad_x
            box_h = max(h, th) + 2 * pad_y
            box = pygame.Surface((box_w, box_h), pygame.SRCALPHA)
            box.fill((51, 51, 51, 230))
            cx = pad_x
            if thumb is not None:
                box.blit(thumb, (cx, (box_h - th) // 2))
                cx += tw + tg
            box.blit(surf, (cx, (box_h - h) // 2))
            boxes.append(box)
        if not boxes:
            return None
        stack_w = max(b.get_width() for b in boxes)
        stack_h = sum(b.get_height() for b in boxes) + gap * (len(boxes) - 1)
        stack = pygame.Surface((stack_w, stack_h), pygame.SRCALPHA)
        y = 0
        for b in boxes:
            stack.blit(b, (stack_w - b.get_width(), y))
            y += b.get_height() + gap
        return stack

    def _push_video_overlays(self, active_toasts):
        """Sync the overlay layer into the playing slideshow mpv. Runs on
        the main loop at the compositor cadence; each slot is re-uploaded
        only when its content key changes. Any socket error drops the
        socket — the video keeps playing, just without overlays.
        """
        sv = self.slideshow_video
        sock = sv.get("sock") if sv else None
        if sock is None:
            return
        state = sv.setdefault("ov_state", {})

        local = time.localtime()
        clock_str = time.strftime("%H:%M:%S", local)
        date_str = time.strftime("%a, %b %-d", local)
        with self.sensors_lock:
            entries = sorted(self.sensors.values(),
                             key=lambda e: ''.join(c for c in e["sort"] if 32 <= ord(c) < 127))
        sensors_key = tuple((e["name"], e["value"], e["stale"]) for e in entries)

        def clock_box():
            box = self._box_surface([self.clock_font.render(clock_str, True, (222, 222, 222))])
            return box, self._box_pos(box.get_size(), "bl")

        def date_box():
            box = self._box_surface([self.clock_font.render(date_str, True, (222, 222, 222))])
            return box, self._box_pos(box.get_size(), "br")

        def sensors_box():
            lines = []
            for e in entries:
                prefix = "❗ " if e["stale"] else ""
                lines.append(self._render_mixed(f"{prefix}{e['name']}: {e['value']}",
                                                self.sensor_font, (222, 222, 222)))
            box = self._box_surface(lines, right_align=True)
            if box is None:
                return None, None
            return box, self._box_pos(box.get_size(), "tr")

        weather_lines = self.weather_lines(self.weather) if self.weather else []

        def weather_box():
            box = self._box_surface([self._render_mixed(line, self.sensor_font, (222, 222, 222))
                                     for line in weather_lines])
            if box is None:
                return None, None
            return box, self._box_pos(box.get_size(), "tl")

        def toasts_box():
            stack = self._toast_stack_surface(active_toasts)
            if stack is None:
                return None, None
            return stack, (self.size[0] - stack.get_width() - 20, 20)

        slots = (
            (self.MPV_OV_CLOCK, clock_str, clock_box),
            (self.MPV_OV_DATE, date_str, date_box),
            (self.MPV_OV_SENSORS, sensors_key, sensors_box),
            (self.MPV_OV_WEATHER, tuple(weather_lines), weather_box),
            (self.MPV_OV_TOASTS, tuple(id(s) for s, _, _ in active_toasts), toasts_box),
        )
        try:
            for slot, key, build in slots:
                if state.get(slot, ("\0missing",))[0] == key:
                    continue
                surf, pos = build()
                if surf is None:
                    if state.get(slot, (None, False))[1]:
                        self._mpv_send(sock, ["overlay-remove", slot])
                    state[slot] = (key, False)
                    continue
                # mpv wants premultiplied BGRA; premul_alpha() needs
                # pygame 2.1.3+, and straight alpha only slightly brightens
                # antialiased edges, so fall back silently.
                out = surf.premul_alpha() if hasattr(surf, "premul_alpha") else surf
                data = pygame.image.tobytes(out, "BGRA")
                path = self._overlay_path(slot)
                with open(path, "wb") as f:
                    f.write(data)
                w, h = surf.get_size()
                self._mpv_send(sock, ["overlay-add", slot, int(pos[0]), int(pos[1]),
                                      path, 0, "bgra", w, h, w * 4])
                state[slot] = (key, True)
            self._mpv_drain(sock)
        except OSError as e:
            log.warning("mpv overlay ipc lost: %s", e)
            try:
                sock.close()
            except OSError:
                pass
            sv["sock"] = None

    def _maybe_restore_video_base(self):
        """Re-spawn the slideshow video when a screen-covering effect that
        pre-empted it clears. Idempotent and cheap — runs each main-loop
        tick. No-op unless the current playback frame is a video that isn't
        already playing.
        """
        if self._effect_active() or self._is_off():
            return
        cur = (self.last_playback or {}).get("current") or {}
        if not self._is_video(cur):
            return
        if self.slideshow_video and self.slideshow_video.get("id") == cur.get("id"):
            return
        self._play_slideshow_video(cur)

    def _spawn_mpv_video(self, url):
        # mpv flags chosen for kiosk use: fullscreen, no on-screen controls,
        # no input handling (we don't want spurious key presses to crash
        # playback), terminal-quiet so journal logs don't drown in spam.
        # --keep-open=no makes mpv exit when the clip ends so we can detect it.
        cmd = [
            "mpv", "--fs", "--no-osc", "--no-input-default-bindings",
            "--no-input-terminal", "--no-terminal", "--really-quiet",
            "--keep-open=no", "--loop-file=no",
            *self._mpv_wid_args(), *self._mpv_focus_args(), *self._mpv_hwdec_args(),
            *self._mpv_cache_args(), url,
        ]
        return subprocess.Popen(cmd, stdin=subprocess.DEVNULL,
                                stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL)

    def _spawn_mpv_scene(self, url):
        # Live RTSP consumer for playScene. low-latency profile + TCP keep
        # a LAN stream glass-to-glass under ~0.5s; mpv exits when the
        # producer stops publishing, which _watch_proc turns into the
        # normal effect-cleared path.
        cmd = [
            "mpv", "--fs", "--no-osc", "--no-input-default-bindings",
            "--no-input-terminal", "--no-terminal", "--really-quiet",
            "--no-audio", "--profile=low-latency", "--rtsp-transport=tcp",
            "--keep-open=no", "--loop-file=no",
            *self._mpv_wid_args(), *self._mpv_focus_args(), *self._mpv_hwdec_args(),
            *self._mpv_cache_args(), url,
        ]
        return subprocess.Popen(cmd, stdin=subprocess.DEVNULL,
                                stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL)

    def _spawn_mpv_audio(self, url, volume=None):
        # 30s cap mirrors public/modules/effects.js (visionOS SystemSound
        # parity). --no-video keeps mpv off the screen.
        cmd = [
            "mpv", "--no-video", "--no-input-default-bindings",
            "--no-input-terminal", "--no-terminal", "--really-quiet",
            "--keep-open=no", "--length=30",
        ]
        if isinstance(volume, (int, float)):
            cmd.append(f"--volume={round(min(max(volume, 0), 1) * 100)}")
        cmd.append(url)
        return subprocess.Popen(cmd, stdin=subprocess.DEVNULL,
                                stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL)

    def _watch_proc(self, attr_name):
        """Background thread: wait for the named subprocess, then null it
        and mark the overlay dirty so the run loop knows to recomposite
        (photo path resumes once `_effect_active` flips back to False).
        """
        proc = getattr(self, attr_name)
        if proc is None:
            return
        proc.wait()
        with self.effect_lock:
            if getattr(self, attr_name) is proc:
                setattr(self, attr_name, None)
                if attr_name == "video_proc":
                    self.video_kind = None
        self._overlay_dirty = True
        log.info("%s ended", attr_name)

    def _play_video(self, url):
        log.info("playVideo %s", url)
        self._start_effect_video(self._spawn_mpv_video, url, "video")

    def _play_scene(self, rtsp_url):
        # A live server-rendered scene (mediamtx RTSP). Same screen tier as
        # the playVideo effect — the two pre-empt each other; the web kiosk
        # consumes the same payload's `whep` URL instead.
        log.info("playScene %s", rtsp_url)
        self._start_effect_video(self._spawn_mpv_scene, rtsp_url, "scene")

    def _start_effect_video(self, spawn, url, kind):
        self._stop_video()
        # An effect video pre-empts a slideshow video (both are fullscreen
        # mpv — running two 1080p decoders would OOM a Pi 3). It's re-applied
        # from last_playback once the effect clears.
        self._stop_slideshow_video()
        try:
            with self.effect_lock:
                self.video_proc = spawn(url)
                self.video_kind = kind
        except FileNotFoundError:
            log.warning("mpv not installed — %s dropped", kind)
            return
        threading.Thread(target=self._watch_proc,
                         args=("video_proc",), daemon=True).start()
        self._overlay_dirty = True

    def _stop_video(self):
        with self.effect_lock:
            p = self.video_proc
            self.video_proc = None
            self.video_kind = None
        if p is not None:
            log.info("stopVideo")
            try:
                p.terminate()
                try:
                    p.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    p.kill()
            except Exception:
                pass
        self._overlay_dirty = True

    def _stop_scene(self):
        # Only tears down a scene — a stopScene broadcast must not kill an
        # unrelated playVideo that happens to hold the effect slot.
        with self.effect_lock:
            if self.video_kind != "scene":
                return
        self._stop_video()

    def _play_audio(self, url, volume=None):
        log.info("playAudio %s", url)
        self._stop_audio()
        try:
            with self.effect_lock:
                self.audio_proc = self._spawn_mpv_audio(url, volume)
        except FileNotFoundError:
            log.warning("mpv not installed — playAudio dropped")
            return
        threading.Thread(target=self._watch_proc,
                         args=("audio_proc",), daemon=True).start()

    def _stop_audio(self):
        with self.effect_lock:
            p = self.audio_proc
            self.audio_proc = None
        if p is not None:
            log.info("stopAudio")
            try:
                p.terminate()
                try:
                    p.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    p.kill()
            except Exception:
                pass

    def _show_text(self, text, bg_hex, image_url):
        log.info("showText %r bg=%s img=%s", text[:40], bg_hex, bool(image_url))
        # The text overlay is painted with pygame, which sits *behind* a
        # fullscreen mpv window — so a playing slideshow video would hide it.
        # Tear it down; it resumes when the text is dismissed.
        self._stop_slideshow_video()
        bg = self._parse_hex(bg_hex)
        sw, sh = self.size

        image_surf = None
        if image_url:
            if not image_url.startswith(("http://", "https://")):
                # Resolve relative URLs (e.g. "/get?id=...") against the
                # broker; the server's HTTP endpoints are served from the
                # same host:port as the WebSocket.
                sep = "" if image_url.startswith("/") else "/"
                image_url = f"{self.cfg['http_base']}{sep}{image_url}"
                # If the URL is one of our own /get / /save endpoints add
                # the access token so the server's auth gate accepts it.
                if "/get" in image_url or "/save" in image_url:
                    image_url += ("&" if "?" in image_url else "?") + \
                        "token=" + urllib.parse.quote(self.cfg["access_token"])
            try:
                r = SESSION.get(image_url, timeout=15)
                r.raise_for_status()
                img = Image.open(io.BytesIO(r.content))
                img.load()
                # CSS gives the image max-width: 25% of screen, no height
                # cap. Keep aspect, fit within that box.
                box_w = sw // 4
                box_h = sh // 2
                if img.width > box_w or img.height > box_h:
                    img.thumbnail((box_w, box_h), Image.LANCZOS)
                if img.mode != "RGB":
                    img = img.convert("RGBA")
                    mode = "RGBA"
                else:
                    mode = "RGB"
                image_surf = pygame.image.fromstring(img.tobytes(), img.size, mode)
            except Exception as e:
                log.warning("showText image fetch failed: %s", e)

        # Auto-size font so the (single-line) text spans most of the screen
        # while still fitting horizontally and vertically. Binary search.
        text_surf = None
        if text:
            text_font_path = self._find_font([
                "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
                "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
            ])
            avail_h = sh - 40
            if image_surf is not None:
                avail_h -= image_surf.get_height() + 20
            avail_w = sw - 40
            lo, hi = 8, max(8, avail_h)
            best = None
            for _ in range(20):
                mid = (lo + hi) // 2
                font = pygame.font.Font(text_font_path, mid)
                w, h = font.size(text)
                if w <= avail_w and h <= avail_h:
                    best = (mid, w, h)
                    lo = mid + 1
                else:
                    hi = mid - 1
                if hi < lo:
                    break
            if best is None:
                # text doesn't fit at minimum size; render anyway
                font = pygame.font.Font(text_font_path, 8)
            else:
                font = pygame.font.Font(text_font_path, best[0])
            text_surf = self._render_mixed(text, font, (255, 255, 255))

        self.text_overlay = {"bg": bg, "image": image_surf, "text": text_surf}
        self._overlay_dirty = True

    def _dismiss_text(self):
        if self.text_overlay is not None:
            log.info("dismissText")
            self.text_overlay = None
            self._overlay_dirty = True

    @staticmethod
    def _parse_hex(s):
        s = (s or "#000000").lstrip("#")
        if len(s) == 3:
            s = "".join(c * 2 for c in s)
        try:
            return (int(s[0:2], 16), int(s[2:4], 16), int(s[4:6], 16))
        except ValueError:
            return (0, 0, 0)

    def _draw_text_overlay(self):
        ov = self.text_overlay
        if ov is None:
            return
        self.screen.fill(ov["bg"])
        sw, sh = self.size
        items = []
        if ov["image"] is not None:
            items.append(ov["image"])
        if ov["text"] is not None:
            items.append(ov["text"])
        if not items:
            return
        gap = 20
        total_h = sum(s.get_height() for s in items) + gap * (len(items) - 1)
        y = (sh - total_h) // 2
        for surf in items:
            x = (sw - surf.get_width()) // 2
            self.screen.blit(surf, (x, y))
            y += surf.get_height() + gap

    def _composite_overlay(self):
        """Re-blit base + clock/date/sensors/toasts onto screen.

        Returns True if anything in the overlay layer is still animating
        (toasts) so the run loop should keep ticking compositor work.
        """
        now_mono = time.monotonic()
        with self.toasts_lock:
            self.toasts = [(s, t, th) for (s, t, th) in self.toasts if t > now_mono]
            active_toasts = list(self.toasts)

        # 0. Effect overlay takes precedence over the photo. Video is
        # drawn by mpv directly (we leave the framebuffer untouched and
        # let mpv's fullscreen window cover us) — this covers both the
        # playVideo effect and a slideshow video; text/image overlay we
        # paint here. A slideshow video still carries the overlay layer:
        # the boxes are shipped into its mpv as OSD bitmaps instead of
        # being blitted (see _push_video_overlays).
        if self._video_on_screen():
            self._push_video_overlays(active_toasts)
            return bool(active_toasts)
        if self.text_overlay is not None:
            self._draw_text_overlay()
            pygame.display.flip()
            return False

        # Server-driven panel-off (HA / displayState=off): the panel is
        # supposed to be dark, so overlays would leak light through any
        # DDC dim — short-circuit to a black frame.
        if self.server_off:
            self.screen.fill((0, 0, 0))
            pygame.display.flip()
            return False

        # 1. base image (or black). The local 'p'-key toggle (force_off)
        # only hides the photo; clock / date / sensors stay visible so the
        # frame still reads as a status surface.
        self.screen.fill((0, 0, 0))
        if not self.force_off and self.base_surface is not None:
            sw, sh = self.size
            iw, ih = self.base_surface.get_size()
            self.screen.blit(self.base_surface, ((sw - iw) // 2, (sh - ih) // 2))

        # 2. clock (bottom-left) + date (bottom-right)
        local = time.localtime()
        clock_str = time.strftime("%H:%M:%S", local)
        date_str = time.strftime("%a, %b %-d", local)
        self._last_clock_str = clock_str
        clock_surf = self.clock_font.render(clock_str, True, (222, 222, 222))
        date_surf = self.clock_font.render(date_str, True, (222, 222, 222))
        self._draw_box([clock_surf], "bl")
        self._draw_box([date_surf], "br")

        # 3. sensors (top-right), sorted by ascii-stripped friendly_name
        with self.sensors_lock:
            entries = sorted(self.sensors.values(),
                             key=lambda e: ''.join(c for c in e["sort"] if 32 <= ord(c) < 127))
        sensor_lines = []
        for e in entries:
            prefix = "❗ " if e["stale"] else ""
            text = f"{prefix}{e['name']}: {e['value']}"
            sensor_lines.append(self._render_mixed(text, self.sensor_font, (222, 222, 222)))
        self._draw_box(sensor_lines, "tr")

        # 3b. weather (top-left)
        if self.weather:
            self._draw_box([self._render_mixed(line, self.sensor_font, (222, 222, 222))
                            for line in self.weather_lines(self.weather)], "tl")

        # 4. toasts (top-right, on top of sensors — matches the web kiosk's
        # z-index stacking). Stagger downward from the top.
        margin, gap, pad_x, pad_y, thumb_gap = 20, 6, 10, 6, 8
        y = margin
        for surf, _, thumb in active_toasts:
            w, h = surf.get_size()
            tw, th = thumb.get_size() if thumb is not None else (0, 0)
            tg = thumb_gap if thumb is not None else 0
            box_w = tw + tg + w + 2 * pad_x
            box_h = max(h, th) + 2 * pad_y
            x = self.size[0] - box_w - margin
            bg = pygame.Surface((box_w, box_h), pygame.SRCALPHA)
            bg.fill((51, 51, 51, 230))
            self.screen.blit(bg, (x, y))
            cx = x + pad_x
            if thumb is not None:
                self.screen.blit(thumb, (cx, y + (box_h - th) // 2))
                cx += tw + tg
            self.screen.blit(surf, (cx, y + (box_h - h) // 2))
            y += box_h + gap

        pygame.display.flip()
        return bool(active_toasts)

    def _query_live_screen_size(self):
        """Ground-truth screen size straight from xrandr.

        SDL enumerates displays/modes once when the video subsystem inits
        and doesn't reliably notice a mode change made by another client
        (node-display's xrandr on/off cycle) afterwards — both
        pygame.display.Info() and get_desktop_sizes() can keep echoing the
        size we launched with. A fresh xrandr process has no such cache.
        """
        try:
            out = subprocess.run(["xrandr", "--query"], capture_output=True,
                                  text=True, timeout=3).stdout
        except Exception:
            return None
        line = next((l for l in out.splitlines() if l.startswith("Screen ")), "")
        if "current" not in line:
            return None
        try:
            w, _x, h = line.split("current", 1)[1].split(",", 1)[0].split()[:3]
            return (int(w), int(h))
        except ValueError:
            return None

    def _resync_screen_size(self):
        """Recreate the pygame surface if the live desktop size changed.

        node-display's xrandr on/off cycle (raspberry-pi.js) can restore a
        different mode than the one we launched with — most often a stale
        small mode left over from a prior off that collapsed the
        framebuffer, latched at boot if our own startup raced node-display's
        first mode discovery. Without this the kiosk kept compositing into a
        wrong-sized surface — and mpv fell back to its own top-level window
        since the captured `_wid` no longer matched — until a full re-exec
        (Ctrl+R) recreated the SDL video subsystem from scratch. Tearing
        down and reinitializing the display subsystem here reproduces that
        same clean slate without restarting the process.
        """
        new_size = self._query_live_screen_size()
        if not new_size or new_size == self.size:
            return
        log.info("screen size changed on wake: %s -> %s; recreating surface",
                  self.size, new_size)
        pygame.display.quit()
        pygame.display.init()
        self.size = new_size
        flags = pygame.FULLSCREEN | pygame.NOFRAME
        self.screen = pygame.display.set_mode(self.size, flags)
        pygame.display.set_caption("RoboFrame")
        pygame.mouse.set_visible(False)
        try:
            self._wid = pygame.display.get_wm_info().get("window")
        except Exception:
            self._wid = None
        self.fetcher.screen_size = self.size
        self.fetcher.keep_only(set())  # old surfaces are pre-scaled to the stale size

    def _is_off(self):
        return self.server_off or self.force_off

    def _set_server_off(self, off):
        was_off = self._is_off()
        self.server_off = off
        log.info("server displayState=%s", "off" if off else "on")
        self._resolve_visibility(was_off)

    def _set_force_off(self, off):
        was_off = self._is_off()
        self.force_off = off
        log.info("local force_off=%s", off)
        self._resolve_visibility(was_off)

    def _resolve_visibility(self, was_off):
        is_off = self._is_off()
        if is_off == was_off:
            return
        if is_off:
            self._stop_slideshow_video()
            self.base_surface = None
            self.current_id = None
            # Repaint immediately so the transition is visually instant.
            # The compositor decides whether to draw overlays based on
            # which off-flavor (server vs force) is active.
            self._composite_overlay()
        else:
            self._resync_screen_size()
            if self.last_playback:
                self._apply_playback(self.last_playback)
        self._send_visibility(not is_off)
        self._send_present(not is_off)

    def _drain_fetch_ready(self):
        """Promote any fetched surfaces and render if one matches `current`."""
        # While holding a "previous" view, render against the peeked post
        # rather than the server's live current.
        if self.nav_override:
            cur_id = self.nav_override.get("id")
        else:
            cur_id = ((self.last_playback or {}).get("current") or {}).get("id")
        rendered = False
        try:
            while True:
                pid, item = self.fetcher.ready_q.get_nowait()
                # the result is already in the cache; ready_q is just a
                # wake-up signal for the main thread.
                if item is None:
                    continue
                if pid == cur_id and pid != self.current_id and not self._is_off():
                    self._present(pid, item)
                    rendered = True
        except queue.Empty:
            pass
        # On re-apply (e.g. wake) the result may already be cached when we
        # got the playback frame — render proactively.
        if not rendered and cur_id and cur_id != self.current_id and not self._is_off():
            s = self.fetcher.get(cur_id)
            if s is not None:
                self._present(cur_id, s)

    def _post_for(self, pid):
        """Resolve the playback post for `pid` so an animated clip can be
        played with its server-supplied metadata (durationMs). Falls back to
        a bare {id} — a clip with unknown length simply loops."""
        if self.nav_override and self.nav_override.get("id") == pid:
            return self.nav_override
        cur = (self.last_playback or {}).get("current") or {}
        if cur.get("id") == pid:
            return cur
        return {"id": pid}

    def _present(self, pid, item):
        """Route a fetched result: a still surface renders through pygame; an
        animated clip (mp4) plays through the same mpv path as a video post."""
        if isinstance(item, AnimatedClip):
            self._play_slideshow_video(self._post_for(pid), src=item.path)
        else:
            self._render(pid, item)

    SAVE_ID_LAG = 1.5  # seconds; see save_target comment in __init__.
    NAV_INTENT_WINDOW = 10.0  # seconds; see _mark_nav_intent.

    def _render(self, pid, surf):
        self.base_surface = surf
        self._composite_overlay()
        self.current_id = pid
        log.info("rendered %s", pid)
        if self.connected:
            self._send_image_ready(pid)
        self._roll_save_id(pid, kind="still")

    def _mark_nav_intent(self):
        """Arm one more post to land as user-requested, so `_roll_save_id`
        promotes the save target the moment it renders instead of waiting out
        the grace window. Called from every key handler that makes the server
        (or this client) put a different post on screen."""
        now = time.monotonic()
        live = self._nav_intents if now < self._nav_intent_until else 0
        self._nav_intents = live + 1
        self._nav_intent_until = now + self.NAV_INTENT_WINDOW

    def _take_nav_intent(self):
        if self._nav_intents <= 0 or time.monotonic() >= self._nav_intent_until:
            self._nav_intents = 0
            return False
        self._nav_intents -= 1
        return True

    def _roll_save_id(self, pid, kind="still"):
        """Advance the SPACE-key save target to `pid` after a grace window —
        until then SPACE still targets the previously-shown post (so a save
        pressed just as the post switches hits the one being looked at).
        A post the user navigated to skips the window entirely: they asked
        for it, so it is what they mean to save.
        Called for stills (on render) and videos/animated clips (once
        playback is actually confirmed — see _slideshow_video_worker).
        `kind` tracks alongside the id, atomically as one tuple, so the
        save toast knows how to fetch its preview thumbnail.
        """
        if self._save_id_timer is not None:
            self._save_id_timer.cancel()
            self._save_id_timer = None
        user_requested = self._take_nav_intent()
        if user_requested or self.save_target[0] is None:
            # Asked for by name, or the first post of the session (no
            # preceding one to protect).
            self.save_target = (pid, kind)
        else:
            t = threading.Timer(self.SAVE_ID_LAG, self._promote_save_id, args=(pid, kind))
            t.daemon = True
            self._save_id_timer = t
            t.start()

    def _promote_save_id(self, pid, kind="still"):
        self.save_target = (pid, kind)

    # -- run loop -----------------------------------------------------------

    # -- keyboard shortcuts -------------------------------------------------
    # Matches the web kiosk's mapping in public/modules/ui.js so the
    # gpio-agent keypad (../gpio-agent/config.json) drives both clients
    # identically: B=block, S=tag list (then digit 0-9), D=displaySync,
    # P=panel off toggle, SPACE=save, T=reshuffle, RIGHT=next, LEFT=previous,
    # Ctrl+R=refresh.
    def _on_key(self, ev):
        k = ev.key
        mods = ev.mod

        if self.awaiting_taglist:
            if pygame.K_0 <= k <= pygame.K_9:
                n = k - pygame.K_0
                if self.tag_lists_count and n < self.tag_lists_count:
                    self._mark_nav_intent()
                    self.conn.send({"sessionId": KIOSK_SESSION_ID,
                                    "action": "setTagList",
                                    "payload": {"listNumber": n}})
                    self.toast(f"Tag list {n}")
                else:
                    self.toast(f"Tag list {n} out of range (0-{max(0, self.tag_lists_count - 1)})")
            else:
                self.toast(f"Press 0-{max(0, self.tag_lists_count - 1)} for tag list")
            self.awaiting_taglist = False
            return

        if k == pygame.K_r and (mods & pygame.KMOD_CTRL):
            self.toast("Refreshing…")
            os.execv(sys.executable, [sys.executable, *sys.argv])
        elif k == pygame.K_b:
            if self.current_id:
                # The server advances off the blocked post; that frame is one
                # the user asked for.
                self._mark_nav_intent()
                self.conn.send({"action": "block",
                                "payload": {"id": self.current_id}})
                self.toast(f"Blocked {self.current_id}")
        elif k == pygame.K_s:
            self.awaiting_taglist = True
            self.toast(f"Tag list (0-{max(0, self.tag_lists_count - 1)})?")
        elif k == pygame.K_d:
            self.is_primary_sync = not self.is_primary_sync
            self.conn.send({"sessionId": KIOSK_SESSION_ID,
                            "action": "displaySync",
                            "payload": {"enabled": self.is_primary_sync}})
            self.toast(f"Display Sync {'ON' if self.is_primary_sync else 'OFF'}")
        elif k == pygame.K_p:
            self._set_force_off(not self.force_off)
            self.toast(f"Image {'hidden' if self.force_off else 'shown'}")
        elif k == pygame.K_SPACE:
            pid, kind = self.save_target
            if pid:
                self.toast(f"Saving {pid}")
                threading.Thread(target=self._save_remote,
                                 args=(pid, kind), daemon=True).start()
        elif k == pygame.K_t:
            self._mark_nav_intent()
            self.conn.send({"sessionId": KIOSK_SESSION_ID, "action": "reshuffle"})
            self.toast("Reshuffling")
        elif k == pygame.K_RIGHT:
            # Forward exits any "previous" hold and returns to live playback.
            self.suppress_until = 0.0
            self.back_steps = 0
            self.nav_override = None
            self._mark_nav_intent()
            self.conn.send({"sessionId": KIOSK_SESSION_ID, "action": "requestNext"})
            self.toast("Next")
        elif k == pygame.K_LEFT:
            self._show_previous()

    TOAST_THUMB_SIZE = 72

    def _fetch_save_thumb(self, pid, kind):
        """Small preview for the save-confirmation toast: a poster frame for
        a true video post, a resized still for an image — same server
        endpoints (and the same poster/convert split) browse.ejs uses for
        its grid thumbnails. An animated source (jxl/gif/webp played as an
        mpv clip) has no cheap preview: `/get?convert=1` transcodes the
        *whole clip* to mp4 server-side (see CLAUDE.md's "Animated posts are
        served as video" note) rather than returning a still, and `poster=1`
        only fires for a true video source (the server gates it on its video
        extension list) — so skip the fetch entirely rather than downloading a
        multi-MB clip just to fail to decode it as an image. Best-effort
        otherwise; any failure just drops the thumbnail and the toast falls
        back to text-only.
        """
        if kind == "animated":
            return None
        try:
            params = {"id": str(pid),
                      "width": str(self.TOAST_THUMB_SIZE),
                      "height": str(self.TOAST_THUMB_SIZE),
                      "bright": "0", "record": "0",
                      "token": self.cfg["access_token"]}
            if kind == "video":
                params["poster"] = "1"
            else:
                params["convert"] = "1"
            r = SESSION.get(f"{self.cfg['http_base']}/get", params=params, timeout=10)
            r.raise_for_status()
            img = Image.open(io.BytesIO(r.content))
            img.load()
            if img.mode != "RGB":
                img = img.convert("RGB")
            scale = min(self.TOAST_THUMB_SIZE / img.width, self.TOAST_THUMB_SIZE / img.height)
            if scale < 1.0:
                img = img.resize((max(1, int(img.width * scale)),
                                  max(1, int(img.height * scale))), Image.LANCZOS)
            return pygame.image.fromstring(img.tobytes(), img.size, "RGB")
        except Exception as e:
            log.warning("save thumb fetch failed for %s: %s", pid, e)
            return None

    def _save_remote(self, pid, kind):
        try:
            r = SESSION.get(f"{self.cfg['http_base']}/save",
                            params={"id": str(pid),
                                    "token": self.cfg["access_token"]},
                            timeout=15)
            text = (r.text or "").strip()[:120] or f"HTTP {r.status_code}"
            # Thumbnail fetch runs after the save itself completes so a slow
            # preview never delays the operation the user actually pressed
            # SPACE for.
            thumb = self._fetch_save_thumb(pid, kind) if r.ok else None
            self.toast(text if r.ok else f"Save failed: {text}", thumb=thumb)
        except Exception as e:
            self.toast(f"Save error: {e}")

    def run(self):
        self.conn.start()
        if self._kbd:
            self._kbd.start()
        clock = pygame.time.Clock()
        running = True
        # The clock overlay updates once per second; that's the natural
        # tick for the overlay layer when nothing else is dirty. Toasts
        # need ~30 Hz for the ~250 ms enter/exit feel; we run the loop at
        # 30 Hz unconditionally but skip flips when nothing changed.
        last_clock_tick = 0
        while running:
            for ev in pygame.event.get():
                if ev.type == pygame.QUIT:
                    running = False
                elif ev.type == pygame.KEYDOWN:
                    if ev.key == pygame.K_ESCAPE:
                        running = False
                    else:
                        self._on_key(ev)
            # Kernel-level keypad/keyboard (evdev). Grabbed devices bypass X
            # focus, so these arrive even while a video owns the screen. Same
            # handling as the pygame KEYDOWN path; a grabbed device never
            # reaches pygame, so the two can't both fire for one press.
            try:
                while True:
                    key, mods = self.key_q.get_nowait()
                    if key == pygame.K_ESCAPE:
                        running = False
                    else:
                        self._on_key(
                            pygame.event.Event(pygame.KEYDOWN, key=key, mod=mods))
            except queue.Empty:
                pass
            try:
                while True:
                    msg = self.frame_q.get_nowait()
                    self._process_ws(msg)
            except queue.Empty:
                pass
            self._drain_fetch_ready()
            # Resume a slideshow video that a now-cleared effect pre-empted.
            self._maybe_restore_video_base()

            # Decide whether to recomposite this tick:
            #   - toasts active → every frame (fade animation)
            #   - sensors/displayState changed → once
            #   - clock second rolled over → once
            now = int(time.time())
            clock_changed = (now != last_clock_tick)
            if self.toasts or self._overlay_dirty or clock_changed:
                last_clock_tick = now
                self._overlay_dirty = bool(self._composite_overlay())
            clock.tick(30)
        if self._kbd:
            self._kbd.stop()
        self._stop_slideshow_video()
        self._stop_video()
        self._stop_audio()
        self.conn.stop()
        pygame.quit()


def main():
    logging.basicConfig(
        level=os.environ.get("LOG_LEVEL", "INFO"),
        format="%(asctime)s %(levelname)s %(name)s %(message)s",
    )
    for handler in logging.getLogger().handlers:
        handler.addFilter(_RedactTokens())
    cfg = load_config()
    log.info("device_id=%s ws=%s", cfg["device_id"], cfg["ws_url"])
    # SDL2 video driver hint: under Openbox/X11 the default is fine; on
    # KMS-only setups set SDL_VIDEODRIVER=kmsdrm before launching.
    socket.setdefaulttimeout(20)
    def _sigterm(*_):
        raise KeyboardInterrupt
    signal.signal(signal.SIGTERM, _sigterm)
    try:
        Kiosk(cfg).run()
    except KeyboardInterrupt:
        log.info("interrupted")


if __name__ == "__main__":
    main()
