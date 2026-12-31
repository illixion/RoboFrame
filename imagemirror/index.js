try { require("dotenv").config(); } catch (_) { /* dotenv is optional; env vars from the shell still work */ }
const express = require('express');
const http = require('http');
const fs = require('fs');
const path = require('path');
const axios = require('axios');
const cookieParser = require('cookie-parser');
const sharp = require('sharp');
const { spawn } = require('child_process');
const { DuckDBInstance } = require('@duckdb/node-api');
const bodyParser = require("body-parser");
const cors = require('cors');
const zlib = require('zlib');
const { loadConfig, pickEnv, isVideoExt, VIDEO_EXTS, VIDEO_MIME } = require('@roboframe/shared');
const { setupBroker } = require('./lib/broker');
const { createSearch } = require('./lib/searchQuery');
const { createTagExpander, identityExpander } = require('./lib/tagExpansion');
const { createHistory } = require('./lib/history');
const { createImageCache } = require('./lib/imageCache');
const { createPrefetcher } = require('./lib/prefetcher');
const { createComputeLimiter } = require('./lib/computeLimiter');
const { createVideoTranscoder } = require('./lib/videoTranscode');
const { createJxlFrames } = require('./lib/jxlFrames');
const { rewriteHlsPlaylist } = require('./lib/hlsPlaylist');
const { createSceneProducer } = require('./lib/sceneProducer');
const { createIngest, IngestError } = require('./lib/ingest');

const config = loadConfig();
const srv = config.server;
const app = express();
const PORT = pickEnv('PORT', srv.port, 3123, { type: 'number' });
const HOST = pickEnv('SERVER_HOST', srv.host, 'localhost');
const RPC_TOKEN = pickEnv('RPC_TOKEN', srv.rpcToken, '');
const ACCESS_TOKEN = pickEnv('ACCESS_TOKEN', config.accessToken, '');

// Any caller of an image API route must present `accessToken` (read-mostly,
// shared with kiosks) or `rpcToken` (privileged). Token comes from the
// `?token=` query parameter or the `X-RoboFrame-Token` header.
function requireToken(req, res, next) {
    const t = req.query.token || req.headers['x-roboframe-token'] || '';
    if (t && (t === ACCESS_TOKEN || t === RPC_TOKEN)) return next();
    res.status(401).send('Unauthorized: invalid or missing token');
}

// Local data store: a single hand-editable JSON file holding blocked
// posts, blocked tags, and the tag list catalog. The broker watches it
// and rebroadcasts the affected slice on any external edit.
const DATA_PATH = pickEnv('DATA_PATH', srv.dataPath, path.join(__dirname, 'data.json'));

// Body parsers / CORS apply to the image API routes. /rpc routes attached by
// the broker register their own body handling where needed.
app.use(bodyParser.json());
app.use(cors());

// Serve the top-level kiosk frontend (the photo frame at /). The same single
// port also serves index.html, sobel.js, auth-overlay.{js,css}, etc.
app.use(express.static(path.join(__dirname, '..', 'public')));

app.use(cookieParser());

app.use(['/get', '/save', '/history', '/history.json', '/addtohistory', '/post', '/search', '/random', '/count', '/browse', '/custom_page', '/rpc/tags.json', '/debug'], requireToken);

// Folder of user-supplied HTML files surfaced by /custom_page (P key
// "custom page" mode on the kiosk). Per-install, gitignored — see README.
const CUSTOM_PAGES_PATH = pickEnv('CUSTOM_PAGES_PATH', srv.customPagesPath, path.join(__dirname, 'custom_pages'));

// Setup view engine
app.set('views', path.join(__dirname, 'views'));
app.set('view engine', 'ejs');

// Resolved from roboframe.config.json[server] with env-var overrides.
const filesOriginalPath = pickEnv('IMAGE_DB_PATH', srv.imageDbPath, '/Volumes/HDD/imagedb');
const mirrorFilesPath = pickEnv('IMAGE_MIRROR_PATH', srv.imageMirrorPath, '/Volumes/HDD/imagedb_mirror');
const SAVE_PATH = pickEnv('SAVE_PATH', srv.savePath, '/tmp');
const DJXL_PATH = pickEnv('DJXL_PATH', srv.djxlPath, 'djxl');
const JXLINFO_PATH = pickEnv('JXLINFO_PATH', srv.jxlinfoPath, 'jxlinfo');

// `/get?vcodec=h264` for video posts — Pi-class kiosks only hardware-decode
// H.264, so the server re-encodes other codecs on demand (see
// lib/videoTranscode.js), capping height to `vmaxh` (default 1080, kiosks 720).
const videoTranscoder = createVideoTranscoder({
  cachePath: pickEnv('VIDEO_CACHE_PATH', srv.video?.cachePath, path.join(__dirname, 'video_cache')),
  maxCacheBytes: pickEnv('VIDEO_CACHE_MAX_BYTES', srv.video?.cacheMaxBytes, 2 * 1024 * 1024 * 1024, { type: 'number' }),
  ffmpegPath: pickEnv('FFMPEG_PATH', srv.video?.ffmpegPath, 'ffmpeg'),
  maxConcurrent: pickEnv('VIDEO_TRANSCODE_CONCURRENCY', srv.video?.transcodeConcurrency, 2, { type: 'number' }),
  // Decodes animated JPEG XL for the encoder (see lib/jxlFrames.js).
  jxlFrames: createJxlFrames({
    binaryPath: pickEnv('JXLFRAMES_PATH', srv.video?.jxlframesPath, ''),
    threads: pickEnv('JXLFRAMES_THREADS', srv.video?.jxlframesThreads, 0, { type: 'number' }),
  }),
});

// Live scene producers (see lib/sceneProducer.js). Kiosks receive scenes
// via the `playScene` effect action; this only supervises the render side.
const sceneProducer = createSceneProducer({
  enabled: pickEnv('SCENES_ENABLED', srv.scenes?.enabled, false, { type: 'boolean' }),
  chromiumPath: pickEnv('SCENES_CHROMIUM_PATH', srv.scenes?.chromiumPath, ''),
  whipBase: pickEnv('SCENES_WHIP_BASE', srv.scenes?.whipBase, 'http://127.0.0.1:8889'),
  producerBase: pickEnv('SCENES_PRODUCER_BASE', srv.scenes?.producerBase, `http://127.0.0.1:${PORT}`),
  streams: srv.scenes?.streams || [],
});
process.on('exit', () => sceneProducer.close());

// Graceful shutdown: snapshot the in-memory slideshow deck before exiting so
// a restart (the deploy git hook sends SIGTERM) resumes the same shuffle
// order and view counts. `exit` handlers can't await, so the async save runs
// here on the termination signals. Guarded so a second signal during the
// write doesn't start a competing snapshot.
let shuttingDown = false;
async function gracefulShutdown(signal) {
  if (shuttingDown) return;
  shuttingDown = true;
  try { await saveRandomRanks(); }
  catch (err) { console.warn(`[shutdown] random_ranks snapshot failed: ${err.message}`); }
  process.exit(0);
}
process.on('SIGTERM', () => gracefulShutdown('SIGTERM'));
process.on('SIGINT', () => gracefulShutdown('SIGINT'));

// Set the default user agent for all Axios requests
axios.defaults.headers.common['User-Agent'] = 'roboframe/1.0';


// Rolling history of post IDs requested (state + dedup/cap logic in lib/history.js)
const history = createHistory({ maxSize: 50 });

// Variant-aware response cache. `/get` resolves through this so the
// prefetcher's pre-converted bytes are returned when a client arrives.
const IMAGE_CACHE_MAX_BYTES = pickEnv('IMAGE_CACHE_MAX_BYTES', srv.cache?.maxBytes, 256 * 1024 * 1024, { type: 'number' });
const PREFETCH_CONCURRENCY = pickEnv('IMAGE_PREFETCH_CONCURRENCY', srv.cache?.prefetchConcurrency, 2, { type: 'number' });
const PREFETCH_DISABLED = pickEnv('IMAGE_PREFETCH_DISABLED', srv.cache?.prefetchDisabled, false, { type: 'boolean' });
const imageCache = createImageCache({ maxBytes: IMAGE_CACHE_MAX_BYTES });
// Variant computes in flight at once, across /get misses and prefetch (see
// lib/computeLimiter.js): each decodes a full-resolution original, so this
// is what bounds transient memory.
const COMPUTE_CONCURRENCY = pickEnv('IMAGE_COMPUTE_CONCURRENCY', srv.cache?.computeConcurrency, 2, { type: 'number' });
const computeLimiter = createComputeLimiter({ concurrency: COMPUTE_CONCURRENCY });
// libvips' operation cache would keep decoded intermediates of recent
// originals alive; the variant cache above already holds every output we
// reuse, so it only costs memory here.
sharp.cache(false);
const prefetcher = createPrefetcher({
  concurrency: PREFETCH_CONCURRENCY,
  enabled: !PREFETCH_DISABLED,
  onError: (err, key) => {
    console.warn(`[prefetch] ${key}: ${err.message}`);
  },
});

const PNG_SIG = Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]);

function pngChunk(type, data) {
  const typeBuf = Buffer.from(type, 'ascii');
  const len = Buffer.alloc(4);
  len.writeUInt32BE(data.length, 0);
  const crcInput = Buffer.concat([typeBuf, data]);
  const crc = Buffer.alloc(4);
  crc.writeUInt32BE(zlib.crc32(crcInput), 0);
  return Buffer.concat([len, typeBuf, data, crc]);
}

/**
 * Split an APNG buffer into an array of { png, delayNum, delayDen } per
 * frame, where `png` is a standalone PNG of that frame. Assumes every
 * frame covers the full canvas — partial-frame APNGs (x/y offsets or
 * disposal compositing) are not supported and would need a real
 * compositor. Sources here are video → APNG so this holds.
 */
function splitApngFrames(buf) {
  if (buf.length < 8 || !buf.slice(0, 8).equals(PNG_SIG)) {
    throw new Error('not a PNG');
  }
  let ihdrChunk = null;
  const ancillary = [];
  const frames = [];
  let cur = null;
  let sawIdat = false;
  let p = 8;
  while (p + 8 <= buf.length) {
    const len = buf.readUInt32BE(p);
    const type = buf.slice(p + 4, p + 8).toString('ascii');
    const dataStart = p + 8;
    const dataEnd = dataStart + len;
    const chunkEnd = dataEnd + 4;
    if (chunkEnd > buf.length) break;
    const whole = buf.slice(p, chunkEnd);

    if (type === 'IHDR') {
      ihdrChunk = whole;
    } else if (type === 'fcTL') {
      const width = buf.readUInt32BE(dataStart + 4);
      const height = buf.readUInt32BE(dataStart + 8);
      const delayNum = buf.readUInt16BE(dataStart + 20);
      const delayDen = buf.readUInt16BE(dataStart + 22);
      cur = { width, height, delayNum, delayDen, idats: [] };
      frames.push(cur);
    } else if (type === 'IDAT') {
      sawIdat = true;
      if (cur) cur.idats.push(whole);
    } else if (type === 'fdAT') {
      const frameData = buf.slice(dataStart + 4, dataEnd);
      cur.idats.push(pngChunk('IDAT', frameData));
    } else if (type === 'IEND') {
      break;
    } else if (type !== 'acTL') {
      if (!sawIdat) ancillary.push(whole);
    }
    p = chunkEnd;
  }

  if (!ihdrChunk) throw new Error('APNG missing IHDR');
  if (frames.length === 0) throw new Error('APNG has no frames');

  const ihdrData = Buffer.from(ihdrChunk.slice(8, 8 + 13));
  const iend = pngChunk('IEND', Buffer.alloc(0));

  return frames.map((f) => {
    const ihdr = Buffer.from(ihdrData);
    ihdr.writeUInt32BE(f.width, 0);
    ihdr.writeUInt32BE(f.height, 4);
    const parts = [PNG_SIG, pngChunk('IHDR', ihdr), ...ancillary, ...f.idats, iend];
    return { png: Buffer.concat(parts), delayNum: f.delayNum, delayDen: f.delayDen };
  });
}

/**
 * Decode an animated JXL to APNG (djxl's only animated output format).
 * Shared by every animated variant path — the WebP/GIF splitters and the
 * mp4 encoder all start from this intermediate.
 * @param {Buffer} imageData - Raw JXL bytes.
 * @returns {Promise<Buffer>} APNG bytes.
 */
function jxlToApng(imageData) {
  return new Promise((resolve, reject) => {
    const chunks = [];
    let err = '';
    const djxl = spawn(DJXL_PATH, ['-', '-', '--output_format', 'apng']);
    djxl.stdout.on('data', (c) => chunks.push(c));
    djxl.stderr.on('data', (c) => { err += c.toString(); });
    djxl.on('error', (e) => reject(new Error(`djxl spawn failed: ${e.message}`)));
    djxl.on('close', (code) => {
      if (code !== 0) return reject(new Error(`djxl exit ${code}: ${err.trim()}`));
      resolve(Buffer.concat(chunks));
    });
    djxl.stdin.on('error', () => {});
    djxl.stdin.end(imageData);
  });
}

/**
 * Convert an animated JXL to animated WebP. djxl emits APNG; we split that
 * into standalone PNG frames in memory and let sharp join them into an
 * animated WebP. Encoding rides on sharp's bundled libvips/libwebp — the
 * same stack already rebuilt by scripts/fix-sharp-libvips.sh — so there's
 * no separate ffmpeg/libwebp binary to keep in step with it. libvips' PNG
 * loader doesn't decode APNG animation itself, hence the explicit per-frame
 * split. This is the no-flag fallback; convert/lowmem serve mp4 instead.
 * @param {Buffer} imageData - Raw JXL bytes.
 * @returns {Promise<Buffer>}
 */
async function convertToAnimatedWebP(imageData) {
  const apngBuf = await jxlToApng(imageData);

  const frames = splitApngFrames(apngBuf);
  // APNG per-frame delay is delayNum/delayDen seconds (delayDen == 0 is spec
  // shorthand for /100); WebP wants it in milliseconds, per frame.
  const delay = frames.map((f) => Math.round(((f.delayNum || 1) / (f.delayDen || 100)) * 1000));
  return sharp(frames.map((f) => f.png), { join: { animated: true } })
    .webp({ quality: 90, effort: 4, loop: 0, delay })
    .toBuffer();
}

/**
 * Convert an animated JXL to a size-capped animated GIF. Same djxl → APNG →
 * per-frame split as convertToAnimatedWebP, but each frame is resized before
 * the join and the result is GIF: this is the `lowmem=1` animated variant for
 * clients that can't decode WebP at all (PSP kiosk) or only in software
 * (Pi-class boards). 256 colors is the price of universal decodability.
 * Reached via `gif=1` — the opt-in that keeps decoder-poor clients on GIF
 * now that plain lowmem serves animated posts as mp4.
 * @param {Buffer} imageData - Raw JXL bytes.
 * @param {number} [width] - Max output width (fit inside, no enlargement).
 * @param {number} [height] - Max output height.
 * @returns {Promise<Buffer>}
 */
async function convertToAnimatedGif(imageData, width, height) {
  const apngBuf = await jxlToApng(imageData);

  const frames = splitApngFrames(apngBuf);
  const delay = frames.map((f) => Math.round(((f.delayNum || 1) / (f.delayDen || 100)) * 1000));
  // Frames are resized individually (identical source dims → identical output
  // dims) because libvips' joined-animation resize needs page-height plumbing
  // that per-frame PNG resize sidesteps.
  const resized = await Promise.all(frames.map((f) =>
    sharp(f.png)
      .resize(width || null, height || null, { fit: 'inside', withoutEnlargement: true })
      .png()
      .toBuffer()));
  return sharp(resized, { join: { animated: true } })
    .gif({ loop: 0, delay, effort: 4 })
    .toBuffer();
}

/**
 * Probe a JXL buffer with jxlinfo and resolve true if it's animated.
 * jxlinfo prints "JPEG XL animation" on the header line for animated files.
 * Resolves false on any failure — caller falls through to the static path.
 * @param {Buffer} imageData
 * @returns {Promise<boolean>}
 */
function isAnimatedJxl(imageData) {
  return new Promise((resolve) => {
    let stdout = '';
    let stderr = '';
    let settled = false;
    const done = (v) => { if (!settled) { settled = true; resolve(v); } };
    const proc = spawn(JXLINFO_PATH, ['/dev/stdin']);
    proc.stdout.on('data', (chunk) => { stdout += chunk.toString(); });
    proc.stderr.on('data', (chunk) => { stderr += chunk.toString(); });
    proc.on('close', (code) => {
      if (code !== 0) console.error(`jxlinfo exit ${code}: ${stderr.trim()}`);
      done(/JPEG XL animation/.test(stdout));
    });
    proc.on('error', (err) => {
      console.error(`jxlinfo spawn failed: ${err.message}`);
      done(false);
    });
    proc.stdin.on('error', () => {});
    proc.stdin.end(imageData);
  });
}

/**
 * Determine if an image is mostly dark
 * @param {Buffer|ArrayBuffer} imageBuffer - Raw image data (Buffer from fs.readFile)
 * @param {number} sampleStep - Pixels to skip for sampling (higher = faster, lower = more accurate)
 * @returns {Promise<boolean>} true if dark, false otherwise
 */
async function isImageDark(imageBuffer, sampleStep = 10) {
    // Ensure we have a Node Buffer (ArrayBuffer => Buffer)
    if (imageBuffer instanceof ArrayBuffer) {
        imageBuffer = Buffer.from(imageBuffer);
    }

    // Get raw RGBA pixel data from sharp
    const { data, info } = await sharp(imageBuffer)
        .raw()
        .ensureAlpha()
        .toBuffer({ resolveWithObject: true });

    let totalBrightness = 0;
    let count = 0;

    for (let y = 0; y < info.height; y += sampleStep) {
        for (let x = 0; x < info.width; x += sampleStep) {
            const idx = (y * info.width + x) * 4; // 4 channels: R,G,B,A
            const r = data[idx];
            const g = data[idx + 1];
            const b = data[idx + 2];
            // Perceived brightness formula
            const brightness = 0.299 * r + 0.587 * g + 0.114 * b;
            totalBrightness += brightness;
            count++;
        }
    }

    const avgBrightness = totalBrightness / count;
    return avgBrightness < 100; // Dark threshold
}

/**
 * Dim an image for ambient/night-light viewing and emit JPEG.
 *
 * Multiplying RGB by `dim` is mathematically equivalent to alpha-blending
 * the source over a black page background — which is what the kiosk does
 * — so the dim is applied in colour space directly and the result needs
 * no alpha channel. JPEG output then plays nicely with hardware decode
 * on Pi-class hardware.
 *
 * @param {Buffer|ArrayBuffer} imageBuffer
 * @param {number} dim - RGB multiplier in (0, 1].
 * @param {number} width
 * @param {number} height
 * @returns {Promise<Buffer>}
 */
async function applyDimAndConvertToJpeg(imageBuffer, dim, width, height) {
    if (imageBuffer instanceof ArrayBuffer) {
        imageBuffer = Buffer.from(imageBuffer);
    }
    if (dim <= 0 || dim > 1) {
        throw new RangeError('dim must be in (0, 1]');
    }

    return sharp(imageBuffer)
        .resize(width || null, height || null, { fit: 'inside', withoutEnlargement: true })
        .flatten({ background: '#000000' })
        .linear(dim, 0)
        .jpeg({ quality: 95, mozjpeg: true })
        .toBuffer();
}
/**
 * Decode a JPEG-XL image to a PNG buffer via djxl. The PNG is the common
 * input to every downstream sharp path (resize, dim, wallpaper compose) —
 * sharp has no native JXL decoder.
 *
 * @param {Buffer} imageData - Raw JXL bytes.
 * @returns {Promise<Buffer>} - PNG bytes.
 */
async function decodeJxlToPng(imageData) {
  return new Promise((resolve, reject) => {
    const outputChunks = [];
    const djxl = spawn(DJXL_PATH, ['-', '-', '--output_format', 'png']);
    djxl.stdin.write(imageData);
    djxl.stdin.end();
    djxl.stdout.on('data', (chunk) => outputChunks.push(chunk));
    djxl.on('close', (code) => {
      if (code !== 0) return reject(new Error(`djxl failed with exit code ${code}`));
      resolve(Buffer.concat(outputChunks));
    });
    djxl.on('error', (err) => reject(new Error(`Failed to start djxl: ${err.message}`)));
  });
}

/**
 * Pick the ambient dim factor for `bright` mode. Already-bright photos use a
 * stronger multiplier so they don't stay glaring at the same level that keeps
 * dark photos readable. Bumped from 0.30/0.15 once the prior contrast-bump
 * (which clipped highlights on bright images) was dropped.
 *
 * @param {Buffer} pngBuffer
 * @returns {Promise<number>}
 */
async function pickAmbientDim(pngBuffer) {
  return (await isImageDark(pngBuffer)) ? 0.32 : 0.20;
}

/**
 * Emit a display JPEG (q95, black-flattened) from any still source. JXL is
 * decoded through djxl first — sharp has no JXL decoder; every other format
 * sharp reads directly, so a library of JPEG/PNG/WebP originals runs the same
 * `convert=1` path the kiosks use. When `bright` is set, also dim the image
 * for ambient/night-light viewing.
 *
 * @param {Buffer} imageData - Raw source bytes.
 * @param {number} width
 * @param {number} height
 * @param {boolean} bright - Apply ambient dim.
 * @param {boolean} isJxl - Source is JPEG-XL.
 * @returns {Promise<Buffer>}
 */
async function convertToDisplayJpeg(imageData, width, height, bright = false, isJxl = true) {
  const pngBuffer = isJxl ? await decodeJxlToPng(imageData) : imageData;
  try {
    if (bright) {
      return await applyDimAndConvertToJpeg(pngBuffer, await pickAmbientDim(pngBuffer), width, height);
    }
    return await convertBufferToJpeg(pngBuffer, width, height, 95);
  } catch (e) {
    throw new Error(`Sharp processing failed: ${e.message}`);
  }
}

// Pi-class kiosks can't sustain WebP software decode at 1080p — JPEG
// hits VideoCore's hardware decoder via MMAL and is ~5× cheaper. Alpha
// is flattened to black so PNG/transparent sources don't render with
// the JPEG default white. `?lowmem=1` lowers quality further to keep
// the kiosk's per-image blob memory down on the prefetch side.
async function convertBufferToJpeg(imageBuffer, width, height, quality = 95) {
  // width/height of 0 (or falsy) → no resize: sharp treats null dimensions as
  // "leave this axis alone", so `resize(null, null)` is a pass-through and the
  // source resolution is preserved.
  return sharp(imageBuffer, { animated: false })
    .resize(width || null, height || null, { fit: 'inside', withoutEnlargement: true })
    .flatten({ background: '#000000' })
    .jpeg({ quality, mozjpeg: true })
    .toBuffer();
}

// Gaussian blur applied to the backdrop copy in wallpaper mode. Tuned for
// 1080-class canvases — large enough that the under-image fill reads as a
// soft wash of colour rather than a recognizable second copy of the photo.
const WALLPAPER_BLUR_SIGMA = 24;
// How close an image's aspect must be to the canvas to crop-fill rather than
// letterbox: crop only when covering would discard no more than this fraction
// of the image's longer side. Beyond it the mismatch is large enough that
// cropping would lose real content, so we fit-inside and fill the gap. Tuned
// to keep a 9:16 image on a 19.5:9 phone (≈18% loss) on the fill side while
// near-fits (16:10 on 16:9, slightly-too-tall on a phone) still crop clean.
const WALLPAPER_MAX_CROP = 0.15;
// Edge-fill detection: sample this many rows/columns at an image's edge and
// treat it as a solid colour when a strong majority of the strip's pixels sit
// within the tolerance of the strip's median colour. Such images
// (illustrations, stickers on flat/transparent backgrounds, screenshots with
// letterbox bars) get that colour extended into the gap on that side instead
// of a blurred copy of the photo, so the subject doesn't ghost through.
// Judging against the median with a conforming-fraction threshold means a
// sticker whose anti-aliased edge or drop shadow touches the border can't
// veto the fill with a handful of outlier pixels, and the tolerance rides out
// JPEG noise and soft gradients across the thin strip.
const WALLPAPER_EDGE_STRIP = 3;
const WALLPAPER_EDGE_TOLERANCE = 24;
const WALLPAPER_EDGE_CONFORM = 0.9;
// Cutout (sticker) detection: an image whose alpha channel has at least this
// fraction of fully transparent pixels was authored to composite onto a
// backdrop, so wallpaper gaps get the flatten colour (black) on every side —
// the transparent background continues seamlessly into the gap no matter how
// much of the subject touches the image edges. Edge-colour heuristics can't
// see this (the subject can occupy half an edge strip), hence the dedicated
// alpha test. Fully transparent pixels don't occur incidentally in photos, so
// a small fraction is already a strong signal.
const WALLPAPER_CUTOUT_ALPHA = 8;
const WALLPAPER_CUTOUT_MIN_FRACTION = 0.02;

// Inspect a strip at one edge (top/bottom/left/right) of a raw RGB buffer and
// return a fill {r,g,b} when the edge reads as a solid colour, else null.
// `data` is tightly packed 3-channel RGB (alpha already flattened out).
function detectSolidEdge(data, width, height, edge) {
  const strip = WALLPAPER_EDGE_STRIP;
  let x0 = 0, x1 = width, y0 = 0, y1 = height;
  if (edge === 'top') y1 = Math.min(strip, height);
  else if (edge === 'bottom') y0 = Math.max(0, height - strip);
  else if (edge === 'left') x1 = Math.min(strip, width);
  else x0 = Math.max(0, width - strip); // right

  // Per-channel histograms → median, robust to outlier pixels (a sticker
  // subject clipping the edge) that would wreck a mean or a min/max spread.
  const hist = [new Uint32Array(256), new Uint32Array(256), new Uint32Array(256)];
  let n = 0;
  for (let y = y0; y < y1; y += 1) {
    for (let x = x0; x < x1; x += 1) {
      const i = (y * width + x) * 3;
      hist[0][data[i]] += 1;
      hist[1][data[i + 1]] += 1;
      hist[2][data[i + 2]] += 1;
      n += 1;
    }
  }
  if (n === 0) return null;
  const median = hist.map((h) => {
    const mid = n / 2;
    let acc = 0;
    for (let v = 0; v < 256; v += 1) {
      acc += h[v];
      if (acc >= mid) return v;
    }
    return 255;
  });

  // Count pixels near the median and average them for the fill colour, so the
  // outliers that were tolerated don't tint the extended background.
  let conforming = 0;
  let sumR = 0, sumG = 0, sumB = 0;
  for (let y = y0; y < y1; y += 1) {
    for (let x = x0; x < x1; x += 1) {
      const i = (y * width + x) * 3;
      const r = data[i], g = data[i + 1], b = data[i + 2];
      const dev = Math.max(Math.abs(r - median[0]), Math.abs(g - median[1]), Math.abs(b - median[2]));
      if (dev > WALLPAPER_EDGE_TOLERANCE) continue;
      sumR += r; sumG += g; sumB += b; conforming += 1;
    }
  }
  if (conforming / n < WALLPAPER_EDGE_CONFORM) return null;
  return { r: Math.round(sumR / conforming), g: Math.round(sumG / conforming), b: Math.round(sumB / conforming) };
}

// A tightly-packed raw RGB rectangle of one solid colour, for compositing into
// a wallpaper gap. Cheaper than round-tripping a generated image through sharp.
function solidRgbRect(width, height, { r, g, b }) {
  const buf = Buffer.allocUnsafe(width * height * 3);
  for (let i = 0; i < buf.length; i += 3) { buf[i] = r; buf[i + 1] = g; buf[i + 2] = b; }
  return buf;
}

/**
 * Compose an image onto a virtual canvas of exactly `width`×`height` for use
 * as a device wallpaper / lock-screen background. A cutout (sticker) — an
 * image with a meaningful share of fully transparent pixels — is always fit
 * whole with plain black in every gap, matching its flattened transparent
 * background. For everything else the aspect mismatch between image and
 * canvas decides the treatment:
 *
 *  - Mismatch small enough that covering discards ≤ WALLPAPER_MAX_CROP of the
 *    longer side → cover-crop, centered, so the canvas fills edge to edge with
 *    no bars. Avoids letterboxing images that nearly fit the display.
 *  - Larger mismatch → fit the whole image inside and fill the gap, which
 *    falls on one axis: top/bottom for an image wider than the canvas,
 *    left/right for one taller. A solid-coloured image edge extends its colour
 *    across the gap on that side (so flat bars / backgrounds continue
 *    seamlessly instead of ghosting through a blur); any remaining gap is
 *    filled by a blurred cover-copy. A wider-than-canvas image on a portrait
 *    phone is biased downward into the notification region (clock area stays
 *    calm); otherwise it's centered.
 *
 * `bright` applies the same ambient dim as the rest of the pipeline.
 *
 * @param {Buffer} imageBuffer - Decoded image bytes (PNG/JPEG/etc; JXL must
 *   already be decoded via decodeJxlToPng).
 * @param {number} width
 * @param {number} height
 * @param {{ bright?: boolean, quality?: number }} [opts]
 * @returns {Promise<Buffer>}
 */
async function composeWallpaper(imageBuffer, width, height, { bright = false, quality = 95 } = {}) {
  if (imageBuffer instanceof ArrayBuffer) imageBuffer = Buffer.from(imageBuffer);

  const meta = await sharp(imageBuffer).metadata();
  const imgAspect = meta.width / meta.height;
  const canvasAspect = width / height;
  // Fraction of the image's longer side a cover-crop would discard.
  const cropLoss = 1 - Math.min(imgAspect / canvasAspect, canvasAspect / imgAspect);

  // Cutout (sticker) test on the alpha plane. A cutout always takes the
  // fit-inside path with black in every gap: its transparent background is
  // flattened to black, so black fill continues it seamlessly no matter what
  // the subject does at the image edges — and cover-cropping a sticker to
  // dodge bars would chop the subject for no benefit.
  let cutout = false;
  if (meta.hasAlpha) {
    const alpha = await sharp(imageBuffer).ensureAlpha().extractChannel(3).raw().toBuffer();
    let transparent = 0;
    for (let i = 0; i < alpha.length; i += 1) {
      if (alpha[i] <= WALLPAPER_CUTOUT_ALPHA) transparent += 1;
    }
    cutout = transparent / alpha.length >= WALLPAPER_CUTOUT_MIN_FRACTION;
  }

  let canvas;
  if (!cutout && cropLoss <= WALLPAPER_MAX_CROP) {
    // Near-fit: fill the canvas, cropping the small overflow.
    canvas = sharp(imageBuffer).resize(width, height, { fit: 'cover', position: 'centre' });
  } else {
    // Far from the canvas aspect: fit the whole image and fill the gap. fit
    // 'inside' makes exactly one axis short — vertical gap if the image is
    // wider than the canvas, horizontal gap if it's taller.
    const fg = await sharp(imageBuffer)
      .resize(width, height, { fit: 'inside' })
      .toBuffer({ resolveWithObject: true });
    const fgW = fg.info.width;
    const fgH = fg.info.height;
    const verticalGap = imgAspect > canvasAspect;

    let left;
    let top;
    if (verticalGap) {
      left = Math.round((width - fgW) / 2);
      // Portrait canvas (phone) → bias the image's center to ~60% down so it
      // sits in the notification area; landscape → true vertical center.
      const centerFrac = height > width ? 0.60 : 0.50;
      top = Math.max(0, Math.min(height - fgH, Math.round(height * centerFrac - fgH / 2)));
    } else {
      left = Math.round((width - fgW) / 2);
      top = Math.round((height - fgH) / 2);
    }
    const gaps = verticalGap
      ? [
          { edge: 'top', size: top, rect: { w: width, h: top, x: 0, y: 0 } },
          { edge: 'bottom', size: height - top - fgH, rect: { w: width, h: height - top - fgH, x: 0, y: top + fgH } },
        ]
      : [
          { edge: 'left', size: left, rect: { w: left, h: height, x: 0, y: 0 } },
          { edge: 'right', size: width - left - fgW, rect: { w: width - left - fgW, h: height, x: left + fgW, y: 0 } },
        ];

    // Read the resized image once as flat RGB so each gap side can check
    // whether its edge is a solid colour worth extending into the gap.
    const flatRgb = cutout ? null : await sharp(fg.data)
      .flatten({ background: '#000000' })
      .raw()
      .toBuffer({ resolveWithObject: true });

    const fills = [];
    let needBlur = false;
    for (const gap of gaps) {
      if (gap.size <= 0) continue;
      const color = cutout ? { r: 0, g: 0, b: 0 } : detectSolidEdge(flatRgb.data, fgW, fgH, gap.edge);
      if (color) {
        fills.push({ input: solidRgbRect(gap.rect.w, gap.rect.h, color), raw: { width: gap.rect.w, height: gap.rect.h, channels: 3 }, top: gap.rect.y, left: gap.rect.x });
      } else {
        needBlur = true;
      }
    }

    // Blur a cover-copy as the base only when a gap still needs it; otherwise a
    // black base suffices (the solid fills + image cover the whole canvas).
    const backdrop = needBlur
      ? await sharp(imageBuffer).resize(width, height, { fit: 'cover', position: 'centre' }).blur(WALLPAPER_BLUR_SIGMA).toBuffer()
      : await sharp({ create: { width, height, channels: 3, background: '#000000' } }).png().toBuffer();
    canvas = sharp(backdrop).composite([...fills, { input: fg.data, top, left }]);
  }

  if (bright) canvas = canvas.linear(await pickAmbientDim(imageBuffer), 0);
  return canvas.flatten({ background: '#000000' }).jpeg({ quality, mozjpeg: true }).toBuffer();
}

const EXT_MIME = {
  jpg: 'image/jpeg', jpeg: 'image/jpeg', png: 'image/png', apng: 'image/apng',
  gif: 'image/gif', webp: 'image/webp', avif: 'image/avif', heic: 'image/heic',
  heif: 'image/heif', jxl: 'image/jxl', bmp: 'image/bmp', tif: 'image/tiff', tiff: 'image/tiff',
  ...VIDEO_MIME,
};
const MIME_EXT = {
  'image/webp': 'webp', 'image/jpeg': 'jpg', 'image/png': 'png',
  'image/apng': 'apng', 'image/gif': 'gif', 'video/mp4': 'mp4',
};

function lookupPostPath(postId) {
  return new Promise((resolve, reject) => {
    db.all(
      "SELECT p.path, posts.tags FROM file_db.posts_paths p JOIN file_db.posts ON posts._id = p._id WHERE p._id = ? LIMIT 1;",
      [postId],
      (err, rows) => {
        if (err) return reject(err);
        if (!rows.length) return resolve(null);
        resolve(rows[0]);
      }
    );
  });
}

// Encode the variant requested by /get (or the prefetcher). Pure async —
// no req/res. Returns { buffer, mime, ext } or throws.
async function computeVariant({ id, convert, bright, width, height, lowmem, wallpaper, gif, h264, vmaxh, vmaxfps, rawanimated }) {
  const row = await lookupPostPath(id);
  if (!row) {
    const err = new Error('Post not found');
    err.code = 'NOT_FOUND';
    throw err;
  }
  const filePath = row.path;
  const isJxl = path.extname(filePath).toLowerCase() === '.jxl';
  let animatedMode = false;
  if (row.tags && row.tags.includes('animated_png')) animatedMode = true;

  let fullFilePath = filePath;
  if (!fs.existsSync(fullFilePath)) {
    fullFilePath = filePath.replace(filesOriginalPath, mirrorFilesPath);
  }
  if (!fs.existsSync(fullFilePath)) {
    const err = new Error(`File not found: ${fullFilePath}`);
    err.code = 'NO_FILE';
    throw err;
  }

  const data = await fs.promises.readFile(fullFilePath);
  if (!animatedMode && isJxl) {
    animatedMode = (await videoTranscoder.isAnimation(id, fullFilePath)) ?? await isAnimatedJxl(data);
  }

  let finalBuffer = data;
  let finalMimeType = 'application/octet-stream';
  const srcExt = path.extname(filePath).slice(1).toLowerCase();

  if (animatedMode) {
    if (rawanimated) {
      // Client decodes the animated source itself (Hypnos: JXL via its
      // WASM decoder, GIF/WebP via `<img>`). Hand back the untouched bytes so
      // no server-side WebP/GIF/mp4 conversion runs.
      finalBuffer = data;
      finalMimeType = EXT_MIME[srcExt] || 'application/octet-stream';
    } else if (gif) {
      // Decoder-poor clients (PSP kiosk) opt back into GIF: they can't play
      // mp4 and can't know a post is animated before fetching, so `gif=1`
      // rides along on every request and the server returns GIF for animated
      // posts / JPEG for stills, transparently.
      finalBuffer = await convertToAnimatedGif(data, width, height);
      finalMimeType = 'image/gif';
    } else if (convert || lowmem || h264) {
      // An animated post as an mp4, whole. Requests normally get it streamed
      // instead (`serveAnimation`); this is for hosts without jxlframes and
      // for a file it can't decode.
      const caps = animationCaps({ convert, lowmem, vmaxh, vmaxfps });
      const apng = await jxlToApng(data);
      const mp4 = await videoTranscoder.animatedToMp4(apng, caps);
      if (mp4) {
        finalBuffer = mp4;
        finalMimeType = 'video/mp4';
      } else {
        // No usable ffmpeg encoder — fall back to the pre-mp4 animated
        // variants so the post still renders somewhere.
        if (lowmem) {
          finalBuffer = await convertToAnimatedGif(data, width, height);
          finalMimeType = 'image/gif';
        } else {
          finalBuffer = await convertToAnimatedWebP(data);
          finalMimeType = 'image/webp';
        }
      }
    } else {
      finalBuffer = await convertToAnimatedWebP(data);
      finalMimeType = 'image/webp';
    }
  } else if (wallpaper) {
    // Compose onto the requested canvas. JXL sources are decoded first since
    // sharp can't read them; everything else sharp handles directly.
    const src = isJxl ? await decodeJxlToPng(data) : data;
    finalBuffer = await composeWallpaper(src, width, height, { bright, quality: lowmem ? 85 : 95 });
    finalMimeType = 'image/jpeg';
  } else if (convert) {
    finalBuffer = await convertToDisplayJpeg(data, width, height, bright, isJxl);
    finalMimeType = 'image/jpeg';
  } else if (lowmem) {
    finalBuffer = await convertBufferToJpeg(data, width, height, 85);
    finalMimeType = 'image/jpeg';
  } else {
    if (EXT_MIME[srcExt]) finalMimeType = EXT_MIME[srcExt];
  }

  const ext = MIME_EXT[finalMimeType] || srcExt;
  return { buffer: finalBuffer, mime: finalMimeType, ext, animated: animatedMode };
}

// Animated posts are delivered as video to every client that can decode it: an
// H.264 mp4 from the video-post encode path (lib/videoTranscode.js). lowmem
// (Pi-class decoders) and convert (the web kiosk, which can't decode JXL at
// all) cap it at 720p30; plain `vcodec=h264` takes the source resolution and
// frame rate unless vmaxh/vmaxfps say otherwise.
function animationCaps({ convert, lowmem, vmaxh, vmaxfps }) {
  return convert || lowmem
    ? { maxHeight: 720, maxFps: 30 }
    : { maxHeight: vmaxh, maxFps: vmaxfps };
}

// `loopfor=<seconds>`: a clip shorter than that is repeated inside the encode
// until it lasts that long, so a kiosk that loops short clips never has to seek
// its hardware decoder back to the start (that flush is what wedges a Pi's
// video firmware). `vmaxsec` ends the encode there. 0 or absent: the clip as
// it is.
function clipLength({ loopfor, vmaxsec }) {
  const max = Number(vmaxsec) || 0;
  return {
    loopFor: Math.max(0, Number(loopfor) || 0),
    maxSec: max > 0 ? Math.min(300, Math.max(1, Math.round(max))) : 0,
  };
}

// The MJPEG variant's size, rate and length, from a /get query. The defaults
// are the PSP kiosk's, and what a `gif` session's animations are warmed at.
function mjpegOptions({ width, height, fps, vmaxsec }) {
  const clamp = (v, lo, hi, dflt) => Math.min(hi, Math.max(lo, Number(v) || dflt));
  return {
    w: clamp(width, 64, 960, 480),
    h: clamp(height, 64, 544, 272),
    fps: clamp(fps, 4, 24, 12),
    sec: clamp(vmaxsec, 2, 60, 15),
  };
}

// An animation's MJPEG goes through the compute limiter: unlike a video's it
// has no hardware decode.
function animationMjpeg(id, filePath, opts, priority = 'interactive') {
  const key = `mjpeg|${id}|${opts.w}x${opts.h}|${opts.fps}|${opts.sec}`;
  if (priority === 'interactive') computeLimiter.promote(key);
  return computeLimiter.run(() => videoTranscoder.mjpeg(id, filePath, opts), { priority, key });
}

// Serve an animated post as video straight from its frames, starting while the
// rest is still being decoded. False, with `res` untouched, when it isn't one,
// the client wants another format, or this host can't: the variant pipeline
// (`computeVariant`) then has it.
async function serveAnimation(req, res, parts, row) {
  const mjpeg = req.query.vcodec === 'mjpeg';
  if (parts.rawanimated || (!mjpeg && (parts.gif || !(parts.convert || parts.lowmem || parts.h264)))) return false;
  const filePath = resolveFilePath(row.path);
  if (!filePath || !await videoTranscoder.isAnimation(parts.id, filePath)) return false;
  if (!await videoTranscoder.available()) return false;
  const gone = () => res.destroyed || res.headersSent;
  const record = (ext, variant) => {
    const range = req.headers.range;
    if (req.query.record === '0' || (range && !/^bytes=0-/.test(range))) return;
    history.addEntry({
      id: parts.id, ext, variant, deviceId: req.query.deviceId ? String(req.query.deviceId) : '',
    });
  };

  if (mjpeg) {
    const file = await animationMjpeg(parts.id, filePath, mjpegOptions(req.query));
    if (gone()) return true;
    if (!file) return false;
    record('mp4', 'convert=1');
    streamVideo(req, res, file, 'video/x-motion-jpeg', parts.id, 'mjpeg');
    return true;
  }

  const { maxHeight, maxFps } = animationCaps(parts);
  const { loopFor, maxSec } = clipLength(req.query);
  const plays = await videoTranscoder.playsFor(parts.id, filePath, loopFor);
  if (gone()) return true;
  const variant = new URLSearchParams(variantQuery(parts));
  if (loopFor) variant.set('loopfor', String(loopFor));
  if (maxSec) variant.set('vmaxsec', String(maxSec));
  const cached = videoTranscoder.cachedFile(parts.id, maxHeight, maxFps, plays, maxSec);
  if (cached) {
    record('mp4', variant.toString());
    streamVideo(req, res, cached, 'video/mp4', parts.id, 'mp4');
    return true;
  }
  if (await videoTranscoder.stream(req, res, parts.id, filePath, maxHeight, maxFps, plays, maxSec, { patient: true })) {
    record('mp4', variant.toString());
    return true;
  }
  return gone();
}

// Have an upcoming post ready before a display asks for it. A still goes
// through the variant cache, where a /get arriving mid-compute shares the
// promise; an animation is encoded into the video cache, where a /get joins
// the running encode.
async function prefetchVariant(parts) {
  const row = await lookupPostPath(parts.id);
  const filePath = row && resolveFilePath(row.path);
  if (filePath && await videoTranscoder.isAnimation(parts.id, filePath) && await videoTranscoder.available()) {
    if (parts.gif) return animationMjpeg(parts.id, filePath, mjpegOptions(parts), 'background');
    if (parts.convert || parts.lowmem) {
      const { maxHeight, maxFps } = animationCaps(parts);
      const { loopFor, maxSec } = clipLength({ loopfor: parts.videoMaxSeconds, vmaxsec: parts.videoMaxSeconds });
      const plays = await videoTranscoder.playsFor(parts.id, filePath, loopFor);
      return videoTranscoder.warm(parts.id, filePath, maxHeight, maxFps, plays, maxSec);
    }
  }
  return imageCache.getOrCompute(parts, () => computeLimiter.run(() => computeVariant(parts),
    { priority: 'background', key: imageCache.keyOf(parts) }));
}

// The /get query that reproduces a variant (everything keyOf keys on but
// the id). /history records it so its page can request exactly the bytes a
// display was sent — a variant-cache hit — instead of re-converting the
// original at some other size.
function variantQuery(parts) {
  const q = new URLSearchParams();
  for (const flag of ['convert', 'bright', 'lowmem', 'wallpaper', 'gif', 'rawanimated']) {
    if (parts[flag]) q.set(flag, '1');
  }
  if (parts.width) q.set('width', String(parts.width));
  if (parts.height) q.set('height', String(parts.height));
  if (parts.h264) q.set('vcodec', 'h264');
  if (parts.vmaxh) q.set('vmaxh', String(parts.vmaxh));
  if (parts.vmaxfps) q.set('vmaxfps', String(parts.vmaxfps));
  return q.toString();
}

function variantKeyParts(query) {
  const id = Number(query.id) || 0;
  return {
    id,
    convert: Boolean(Number(query.convert) || 0),
    bright: Boolean(Number(query.bright) || 0),
    // Width/height are optional: 0 means "no resize" (deliver at the source
    // resolution). Clients that want a server-side downscale pass them.
    width: Math.max(0, Number(query.width) || 0),
    height: Math.max(0, Number(query.height) || 0),
    lowmem: Boolean(Number(query.lowmem) || 0),
    wallpaper: Boolean(Number(query.wallpaper) || 0),
    gif: Boolean(Number(query.gif) || 0),
    // `vcodec=h264` on an animated post asks for H.264 mp4 (a client that
    // renders video-as-image, e.g. Hypnos). vmaxh/vmaxfps cap the encode
    // (0 = source resolution / frame rate); absent → 0.
    h264: query.vcodec === 'h264',
    vmaxh: Math.max(0, Number(query.vmaxh) || 0),
    vmaxfps: Math.max(0, Number(query.vmaxfps) || 0),
    // `rawanimated=1`: deliver an animated post as its untouched source rather
    // than a converted WebP/GIF/mp4 — for clients that decode animated JXL/GIF/
    // WebP themselves (Hypnos: JXL via its WASM decoder, GIF/WebP via
    // `<img>`). Stills are unaffected (already served raw).
    rawanimated: Boolean(Number(query.rawanimated) || 0),
  };
}

// Resolve the on-disk path for a post, falling back from the original to the
// mirror location. Shared by the video streaming path and computeVariant.
function resolveFilePath(rawPath) {
  if (fs.existsSync(rawPath)) return rawPath;
  const fallback = rawPath.replace(filesOriginalPath, mirrorFilesPath);
  if (fs.existsSync(fallback)) return fallback;
  return null;
}

// Stream a video file with single-range support. Multi-range and suffix-only
// (`bytes=-N`) requests fall back to a 200 full-body response.
function streamVideo(req, res, filePath, mime, postId, ext) {
  let cancelled = false;
  res.on('close', () => { if (!res.writableEnded) cancelled = true; });

  fs.stat(filePath, (err, stat) => {
    if (cancelled || res.headersSent) return;
    if (err) {
      console.error(`Video stat failed for ${filePath}:`, err.message);
      res.status(500).send('Failed to read video');
      return;
    }
    const size = stat.size;
    const range = req.headers.range;
    res.setHeader('Content-Type', mime);
    res.setHeader('Content-Disposition', `inline; filename="${postId}.${ext}"`);
    res.setHeader('Accept-Ranges', 'bytes');

    let start = 0;
    let end = size - 1;
    let status = 200;
    if (range) {
      const m = /^bytes=(\d+)-(\d*)$/.exec(range);
      if (m) {
        const s = Number(m[1]);
        const e = m[2] === '' ? size - 1 : Number(m[2]);
        if (Number.isFinite(s) && Number.isFinite(e) && s <= e && e < size) {
          start = s;
          end = e;
          status = 206;
          res.setHeader('Content-Range', `bytes ${start}-${end}/${size}`);
        } else {
          res.setHeader('Content-Range', `bytes */${size}`);
          res.status(416).end();
          return;
        }
      }
    }
    res.setHeader('Content-Length', String(end - start + 1));
    res.status(status);
    const stream = fs.createReadStream(filePath, { start, end });
    stream.on('error', (streamErr) => {
      console.error(`Video stream error for ${filePath}:`, streamErr.message);
      if (!res.headersSent) res.status(500).end();
      else res.destroy();
    });
    stream.pipe(res);
  });
}

async function processRequestV2(req, res) {
  let cancelled = false;
  req.on('aborted', () => { cancelled = true; });
  res.on('close', () => {
    if (!res.writableEnded) cancelled = true;
  });

  const parts = variantKeyParts(req.query);
  if (!parts.id) {
    if (!res.headersSent) res.status(400).send('Missing post ID');
    return;
  }

  try {
    // Videos: stream from disk, bypassing the sharp pipeline and the variant
    // cache. They can be up to ~100MB each so we never buffer them in RAM.
    const row = await lookupPostPath(parts.id);
    if (cancelled || res.headersSent) return;
    if (!row) {
      res.status(404).send('Post not found');
      return;
    }
    const srcExt = path.extname(row.path).slice(1).toLowerCase();
    if (isVideoExt(srcExt)) {
      const filePath = resolveFilePath(row.path);
      if (!filePath) {
        res.status(500).send('An error occurred while sending the file.');
        return;
      }
      // `poster=1`: a first-frame JPEG instead of the video itself — a
      // contact-sheet thumbnail a client can fetch with plain fetch()+blob,
      // the same as any image, rather than through a `<video>` element's own
      // network pipeline (which browsers throttle or suspend on a
      // backgrounded tab, independent of whatever's actually visible on
      // screen). Never recorded in /history — it's a thumbnail fetch, not a
      // view. width/height resize same as a normal thumbnail; omitted means
      // the cached frame's native size.
      if (req.query.poster === '1') {
        const posterPath = await videoTranscoder.poster(parts.id, filePath);
        if (cancelled || res.headersSent) return;
        if (!posterPath) {
          res.status(503).send('Poster unavailable');
          return;
        }
        const width = Number(req.query.width) || 0;
        const height = Number(req.query.height) || 0;
        const raw = await fs.promises.readFile(posterPath);
        const jpeg = (width || height) ? await convertBufferToJpeg(raw, width, height, 85) : raw;
        if (cancelled || res.headersSent) return;
        res.type('image/jpeg').send(jpeg);
        return;
      }

      // Record videos in /history like images. Playback issues many Range
      // requests per view — only the opening request (no Range, or one that
      // starts at byte 0) counts, so mid-file seeks don't re-bump the entry.
      const range = req.headers.range;
      if (req.query.record !== '0' && req.query.vcodec !== 'hlsseg'
          && (!range || /^bytes=0-/.test(range))) {
        history.addEntry({
          id: parts.id,
          ext: srcExt,
          deviceId: req.query.deviceId ? String(req.query.deviceId) : '',
        });
      }
      // vcodec=mjpeg: capped, silent MJPEG for decoder-poor clients (the PSP
      // kiosk splits it on SOI markers and plays via its JPEG decoder). Built
      // fully into the cache before serving, so the response is a complete
      // file with Content-Length. A failed/absent ffmpeg is a 503 the client
      // treats as "skip this post".
      if (req.query.vcodec === 'mjpeg') {
        const file = await videoTranscoder.mjpeg(parts.id, filePath, mjpegOptions(req.query));
        if (cancelled || res.headersSent) return;
        if (file) streamVideo(req, res, file, 'video/x-motion-jpeg', parts.id, 'mjpeg');
        else res.status(503).send('mjpeg transcode unavailable');
        return;
      }
      // vcodec=hls: HLS fMP4 for AVPlayer (NativeClient's path for
      // containers it can't open) and Safari/WebKit `<video>`. Neither plays
      // an unbounded chunked mp4, but both play HLS starting on segment 0
      // while the rest still encodes. The
      // playlist's segment URIs are rewritten to authenticated, relative
      // `get?vcodec=hlsseg` URLs so segment fetches carry the token and any
      // reverse-proxy path prefix (lib/hlsPlaylist.js).
      if (req.query.vcodec === 'hls' && await videoTranscoder.available()) {
        const vmaxh = req.query.vmaxh === '0'
          ? 0 : Math.min(4320, Math.max(240, Number(req.query.vmaxh) || 1080));
        const vmaxfps = req.query.vmaxfps === '0'
          ? 0 : Math.max(1, Number(req.query.vmaxfps) || 30);
        const dir = await videoTranscoder.hls(parts.id, filePath, vmaxh, vmaxfps);
        if (cancelled || res.headersSent) return;
        if (dir) {
          try {
            const raw = await fs.promises.readFile(path.join(dir, 'index.m3u8'), 'utf8');
            const token = req.query.token || req.headers['x-roboframe-token'] || '';
            const rewritten = rewriteHlsPlaylist(raw, { id: parts.id, vmaxh, vmaxfps, token });
            res.setHeader('Content-Type', 'application/vnd.apple.mpegurl');
            // A completed (ENDLIST) playlist is a stable VOD; a growing one must
            // be re-fetched so the player picks up new segments.
            res.setHeader('Cache-Control', raw.includes('#EXT-X-ENDLIST') ? 'public, max-age=3600' : 'no-cache');
            res.send(rewritten);
            return;
          } catch { /* fall through to raw on read error */ }
        }
      }
      // vcodec=hlsseg: one HLS segment (init.mp4 / seg_NNN.m4s) from the
      // variant's cache dir, Range-capable. The name is validated to block
      // path traversal.
      if (req.query.vcodec === 'hlsseg') {
        const vmaxh = req.query.vmaxh === '0'
          ? 0 : Math.min(4320, Math.max(240, Number(req.query.vmaxh) || 1080));
        const vmaxfps = req.query.vmaxfps === '0'
          ? 0 : Math.max(1, Number(req.query.vmaxfps) || 30);
        const seg = String(req.query.seg || '');
        if (!/^(init\.mp4|seg_\d+\.m4s)$/.test(seg)) {
          res.status(400).send('bad segment');
          return;
        }
        // A segment fetch marks the encode as watched, so it isn't
        // preempted as an orphan mid-playback.
        videoTranscoder.touchHls(parts.id, vmaxh, vmaxfps);
        const segPath = path.join(videoTranscoder.hlsDir(parts.id, vmaxh, vmaxfps), seg);
        if (fs.existsSync(segPath)) streamVideo(req, res, segPath, 'video/mp4', parts.id, 'mp4');
        else res.status(404).send('segment not found');
        return;
      }
      // vcodec=h264: serve/build the hardware-decodable variant. Cache hits
      // stream like any file (Range-capable); a miss joins or starts the
      // shared encode and streams it live. Sources already fitting the caps
      // go raw. `vmaxh`/`vmaxfps` cap output height/frame rate; `0` means no
      // cap (Pi kiosks send 720/30, Hypnos sends 0/0 for the source
      // geometry). Absent vmaxh keeps the 1080 default; absent vmaxfps keeps
      // 30. A capped request comes from a decoder-limited client, so when
      // the transcode can't run (busy, ffmpeg missing, cache volume gone)
      // it gets a 503 — the client skips the post — never a raw file its
      // decoder can't take. An uncapped request falls back to raw.
      if (req.query.vcodec === 'h264') {
        const vmaxh = req.query.vmaxh === '0'
          ? 0 : Math.min(4320, Math.max(240, Number(req.query.vmaxh) || 1080));
        const vmaxfps = req.query.vmaxfps === '0'
          ? 0 : Math.max(1, Number(req.query.vmaxfps) || 30);
        const capped = vmaxh > 0 || vmaxfps > 0;
        const { loopFor, maxSec } = clipLength(req.query);
        const plays = loopFor > 0 ? await videoTranscoder.playsFor(parts.id, filePath, loopFor) : 1;
        if (cancelled || res.headersSent) return;
        const cached = videoTranscoder.cachedFile(parts.id, vmaxh, vmaxfps, plays, maxSec);
        if (cached) {
          streamVideo(req, res, cached, 'video/mp4', parts.id, 'mp4');
          return;
        }
        if (plays > 1 || await videoTranscoder.sourceNeedsTranscode(parts.id, filePath, vmaxh, vmaxfps)) {
          if (cancelled || res.headersSent) return;
          if (await videoTranscoder.stream(req, res, parts.id, filePath, vmaxh, vmaxfps, plays, maxSec)) return;
          if (capped) {
            if (cancelled || res.headersSent) return;
            res.setHeader('Retry-After', '5');
            res.status(503).send('transcoder busy or unavailable');
            return;
          }
        }
      }
      if (cancelled || res.headersSent) return;
      streamVideo(req, res, filePath, EXT_MIME[srcExt], parts.id, srcExt);
      return;
    }

    if (await serveAnimation(req, res, parts, row)) return;
    if (cancelled || res.headersSent) return;

    // A viewer is waiting: jump a queued prefetch of this same variant (the
    // cache's single-flight hands us its promise) and run interactive.
    const variantKey = imageCache.keyOf(parts);
    computeLimiter.promote(variantKey);
    const entry = await imageCache.getOrCompute(parts,
      () => computeLimiter.run(() => computeVariant(parts), { key: variantKey }));
    if (cancelled || res.headersSent) return;
    // Record in /history's per-display log. `deviceId` comes from the kiosk's
    // /get query; requests without one (iOS Shortcuts via /random, etc.)
    // bucket under `others`. `record=0` opts out entirely — used by the
    // /history page's own thumbnail fetches (and clients that record via
    // /addtohistory) so viewing history doesn't re-record into `others`.
    if (req.query.record !== '0') {
      history.addEntry({
        id: parts.id,
        ext: entry.ext,
        deviceId: req.query.deviceId ? String(req.query.deviceId) : '',
        variant: variantQuery(parts),
      });
    }
    res.setHeader('Content-Type', entry.mime);
    res.setHeader('Content-Disposition', `inline; filename="${parts.id}.${entry.ext}"`);
    res.send(entry.buffer);
  } catch (err) {
    if (cancelled || res.headersSent) return;
    if (err.code === 'NOT_FOUND') {
      console.error(`No DB entry for post ID: ${parts.id}`);
      res.status(404).send('Post not found');
    } else if (err.code === 'NO_FILE') {
      console.error(err.message);
      res.status(500).send('An error occurred while sending the file.');
    } else {
      console.error('Error processing image:', err);
      res.status(500).send('Image conversion failed');
    }
  }
}

let searchRef = null;
let brokerRef = null;
let incrementDisplayCountRef = null;

// Connect to DuckDB
const DUCKDB_PATH = pickEnv('DUCKDB_PATH', srv.duckdbPath, 'posts.duckdb');
// Cap DuckDB's intra-query parallelism. A match-set build is a full scan of
// the posts table that DuckDB would otherwise fan out across every core,
// starving sharp/djxl and the event loop; half the cores keeps the box
// responsive while the scan runs. Non-positive / non-finite → DuckDB default
// (all cores). Applied at instance creation, not hot-reloadable.
const DUCKDB_THREADS = pickEnv('DUCKDB_THREADS', srv.duckdbThreads, 4, { type: 'number' });
// DuckDB's own default memory limit is 80% of RAM, and its buffer pool keeps
// every page of the file DB it has read (a posts_tags scan pulls in over a GB)
// until it hits that limit, so the process just grows. A bound makes it evict
// file pages (re-readable) first; the in-memory state it must keep —
// random_ranks and the materialized match sets — spills to the temp dir past
// the limit instead of failing.
// 768MB default: the posts file lives on local disk, so a smaller pool leans
// on the OS page cache instead of pinning pages in this process, while leaving
// headroom above the ~400MB steady-state working set (random_ranks + ART index
// + materialized match sets) so IN_MEMORY_TABLE doesn't spill on every refill.
const DUCKDB_MEMORY_LIMIT = pickEnv('DUCKDB_MEMORY_LIMIT', srv.duckdbMemoryLimit, '768MB');
const DUCKDB_TEMP_DIR = pickEnv('DUCKDB_TEMP_DIR', srv.duckdbTempDir, path.join(__dirname, '.duckdb_tmp'));
// How often the in-memory random_ranks table (random ordering + per-post
// display_count) is rebuilt from scratch — reshuffling the deck and zeroing
// view counts so the slideshow doesn't ossify around the same images.
// Configurable in hours; `0` (or any non-positive / non-finite value)
// disables the periodic rebuild entirely, leaving the ranks created at
// startup in place until the next manual reshuffle.
const RANDOM_RANK_REFRESH_HOURS = pickEnv('RANDOM_RANK_REFRESH_HOURS', srv.slideshow?.rankRefreshHours, 24, { type: 'number' });
const RANDOM_RANK_REFRESH_INTERVAL_MS = RANDOM_RANK_REFRESH_HOURS > 0
  ? RANDOM_RANK_REFRESH_HOURS * 60 * 60 * 1000
  : 0;
// Where the in-memory random_ranks deck (shuffle order + per-post view
// counts) is snapshotted on a clean shutdown so a restart — notably the
// deploy git hook — resumes the same deck instead of re-shuffling and
// zeroing every view count. Written only on graceful exit (SIGTERM/SIGINT);
// the hot path stays purely in-memory so ad-hoc/quick slideshows never touch
// disk. Empty string disables persistence entirely (always a fresh deck).
const RANK_STATE_PATH = pickEnv('RANK_STATE_PATH', srv.slideshow?.rankStatePath, path.join(__dirname, 'random_ranks.parquet'));

// Directories newly archived files may be added from (POST /ingest). Empty
// keeps the library read-only.
const INGEST_ROOTS = srv.ingest?.roots || [];
let ingestRef = null;
let ingestedRef = null;

// Unwrap @duckdb/node-api list values (DuckDBListValue { items: [...] }) into
// plain JS arrays, matching how the old `duckdb` package returned VARCHAR[]
// columns like `tags`. BIGINT columns are left as BigInt — callers already
// handle that via Number()/bigint JSON replacers, so behavior is unchanged.
function normalizeValue(v) {
  if (v && typeof v === 'object' && Array.isArray(v.items)) return v.items.map(normalizeValue);
  return v;
}
function normalizeRow(row) {
  const out = {};
  for (const k of Object.keys(row)) out[k] = normalizeValue(row[k]);
  return out;
}

// Callback-compatible shim over a neo-API connection, preserving the
// db.run(sql, cb) and db.all(sql, [params], cb) signatures that the rest of
// this file — and lib/searchQuery.js, plus its test stubs — depend on.
function wrapConnection(connection) {
  return {
    connection,
    run(sql, cb) {
      connection.run(sql).then(() => cb && cb(null), (err) => cb && cb(err));
    },
    all(sql, paramsOrCb, maybeCb) {
      const cb = typeof paramsOrCb === 'function' ? paramsOrCb : maybeCb;
      const params = typeof paramsOrCb === 'function' ? undefined : paramsOrCb;
      const reader = params === undefined
        ? connection.runAndReadAll(sql)
        : connection.runAndReadAll(sql, params);
      reader.then(
        (r) => cb && cb(null, r.getRowObjects().map(normalizeRow)),
        (err) => cb && cb(err),
      );
    },
  };
}

// In-memory DB is the main connection; assigned in the async init IIFE below
// once the neo-API instance + connection are open (both are created async).
let db;

async function attachReadOnlyFileDb() {
  return new Promise((resolve, reject) => {
    const mode = INGEST_ROOTS.length ? 'READ_WRITE' : 'READ_ONLY';
    db.run(`ATTACH '${DUCKDB_PATH}' AS file_db (${mode});`, (err) => {
      if (err) return reject(err);
      console.log(`Attached file_db (${mode}).`);
      resolve();
    });
  });
}

function allAsync(sql) {
  return new Promise((resolve, reject) => db.all(sql, (err, rows) => (err ? reject(err) : resolve(rows || []))));
}

// What the attached library ships determines how tag queries run. posts_tags
// (the inverted index) marks the unflattened layout: posts carry only their
// direct tags, so queries MUST expand through the alias/implication tables —
// and the index is what makes those wide expansions cheap (id-list probes).
// Without posts_tags the library is either flattened (implications baked into
// every row, expansion would re-match the same posts through a pathologically
// wide && ARRAY[...] scan) or a folder import with no relations at all; both
// want identity expansion and the array-scan fallback.
async function detectFileDbTables() {
  const rows = await allAsync(`SELECT table_name FROM duckdb_tables() WHERE database_name = 'file_db';`);
  return new Set(rows.map((r) => String(r.table_name)));
}

async function loadTagExpander(tables) {
  if (!tables.has('posts_tags') || (!tables.has('tag_aliases') && !tables.has('tag_implications'))) {
    return identityExpander();
  }
  const aliases = new Map();
  if (tables.has('tag_aliases')) {
    const rows = await allAsync(`SELECT antecedent_name, consequent_name FROM file_db.tag_aliases WHERE status = 'active';`);
    for (const r of rows) aliases.set(String(r.antecedent_name), String(r.consequent_name));
  }
  const implications = new Map();
  if (tables.has('tag_implications')) {
    const rows = await allAsync(`SELECT antecedent_name, consequent_name FROM file_db.tag_implications WHERE status = 'active';`);
    for (const r of rows) {
      const ante = String(r.antecedent_name);
      let arr = implications.get(ante);
      if (!arr) { arr = []; implications.set(ante, arr); }
      arr.push(String(r.consequent_name));
    }
  }
  console.log(`Tag expansion loaded: ${aliases.size} aliases, ${implications.size} implication antecedents`);
  return createTagExpander({ aliases, implications });
}

async function refreshRandomRanks() {
  return new Promise((resolve, reject) => {
    db.run(`DROP TABLE IF EXISTS random_ranks;`, (err) => {
      if (err) return reject(err);

      db.run(`
        CREATE TABLE random_ranks AS
        SELECT _id, RANDOM() AS random_rank, 0 AS display_count
        FROM file_db.posts;
      `, (err) => {
        if (err) return reject(err);
        console.log("Created in-memory random_ranks from file_db.posts");
        resolve();
      });
    });
  });
}

// Tracks whether random_ranks has been created this run, so a shutdown that
// fires before init finishes doesn't try to snapshot a table that isn't there.
let ranksReady = false;

// Boot-time deck load. If a snapshot from a previous clean exit exists, seed
// random_ranks from it — reconciled against the *current* library so posts
// added since the snapshot get a fresh rank + zero count and posts removed
// since drop out. Any read failure (missing/corrupt/schema drift) falls back
// to a fresh deck, so a bad snapshot can never wedge startup.
async function loadRandomRanks() {
  if (!RANK_STATE_PATH || !fs.existsSync(RANK_STATE_PATH)) {
    return refreshRandomRanks();
  }
  try {
    await new Promise((resolve, reject) => {
      db.run(`DROP TABLE IF EXISTS random_ranks;`, (err) => (err ? reject(err) : resolve()));
    });
    await new Promise((resolve, reject) => {
      db.run(`
        CREATE TABLE random_ranks AS
        SELECT p._id,
               COALESCE(s.random_rank, RANDOM()) AS random_rank,
               COALESCE(s.display_count, 0)      AS display_count
        FROM file_db.posts p
        LEFT JOIN read_parquet('${RANK_STATE_PATH.replace(/'/g, "''")}') s ON s._id = p._id;
      `, (err) => (err ? reject(err) : resolve()));
    });
    console.log(`Restored random_ranks deck from ${RANK_STATE_PATH}`);
  } catch (err) {
    console.warn(`[random_ranks] snapshot restore failed (${err.message}) — starting from a fresh deck`);
    await refreshRandomRanks();
  }
}

// Snapshot the live deck to disk. Writes to a temp sibling then renames so a
// crash mid-write can't leave a truncated file the next boot would reject.
// Synchronous-friendly: awaited from the shutdown path before process.exit.
async function saveRandomRanks() {
  if (!RANK_STATE_PATH || !ranksReady || !db) return;
  const tmp = `${RANK_STATE_PATH}.tmp`;
  await new Promise((resolve, reject) => {
    db.run(`COPY random_ranks TO '${tmp.replace(/'/g, "''")}' (FORMAT PARQUET);`, (err) => (err ? reject(err) : resolve()));
  });
  await fs.promises.rename(tmp, RANK_STATE_PATH);
  console.log(`Saved random_ranks deck to ${RANK_STATE_PATH}`);
}


(async () => {
  try {
    const threads = Number(DUCKDB_THREADS);
    const instanceConfig = { temp_directory: DUCKDB_TEMP_DIR };
    if (Number.isFinite(threads) && threads > 0) instanceConfig.threads = String(Math.floor(threads));
    if (DUCKDB_MEMORY_LIMIT && String(DUCKDB_MEMORY_LIMIT) !== '0') instanceConfig.memory_limit = String(DUCKDB_MEMORY_LIMIT);
    const instance = await DuckDBInstance.create(':memory:', instanceConfig);
    db = wrapConnection(await instance.connect());
    if (instanceConfig.threads) console.log(`DuckDB threads capped at ${instanceConfig.threads}`);
    console.log(`DuckDB memory limit ${instanceConfig.memory_limit || 'default (80% of RAM)'}, spill dir ${DUCKDB_TEMP_DIR}`);
    await attachReadOnlyFileDb();
    if (INGEST_ROOTS.length) {
      ingestRef = createIngest({ connection: await instance.connect(), roots: INGEST_ROOTS });
    }
    await loadRandomRanks();
    ranksReady = true;

    if (RANDOM_RANK_REFRESH_INTERVAL_MS > 0) {
      setInterval(refreshRandomRanks, RANDOM_RANK_REFRESH_INTERVAL_MS);
      console.log(`random_ranks refresh scheduled every ${RANDOM_RANK_REFRESH_HOURS}h`);
    } else {
      console.log('random_ranks periodic refresh disabled (rankRefreshHours <= 0)');
    }

    const fileDbTables = await detectFileDbTables();
    const expander = await loadTagExpander(fileDbTables);
    const hasPostsTags = fileDbTables.has('posts_tags');
    if (hasPostsTags) console.log('posts_tags inverted index found — tag queries route through it');

    // The server is the single DuckDB reader. It feeds the slideshow
    // orchestrator, which broadcasts a `playback` channel over WebSocket
    // and is what every kiosk renders from.
    const search = createSearch({ db, expander, hasPostsTags });
    searchRef = search;

    // New posts join the deck unseen; `refresh` rebuilds the match sets so
    // queries see them. A sender of many batches sets it on the last one only.
    ingestedRef = async (newPostIds, refresh) => {
        if (newPostIds.length) {
            await new Promise((resolve, reject) => db.run(
                `INSERT INTO random_ranks SELECT v.id, RANDOM(), 0 FROM (VALUES ${newPostIds.map((id) => `(${id})`).join(',')}) v(id);`,
                (err) => (err ? reject(err) : resolve())));
        }
        if (refresh) search.clearCache();
    };

    const reshuffle = async () => {
        await refreshRandomRanks();
        if (search?.clearCache) search.clearCache();
    };

    // No cache interaction: match-set membership doesn't depend on view
    // counts, and page queries read display_count live from random_ranks.
    // Returns a promise that resolves once the UPDATE has committed so a
    // caller can order it before its next deck read — /random awaits it so
    // back-to-back picks never re-draw a post whose bump is still in flight.
    const incrementDisplayCount = (id) => {
        const numeric = Number(id);
        if (!Number.isFinite(numeric)) return Promise.resolve();
        return new Promise((resolve) => {
            db.run(`UPDATE random_ranks SET display_count = display_count + 1 WHERE _id = ${numeric};`, (err) => {
                if (err) console.warn(`[display_count] update failed for _id=${numeric}: ${err.message}`);
                resolve();
            });
        });
    };
    incrementDisplayCountRef = incrementDisplayCount;

    // Wire the WebSocket broker (and HA bridge if configured) onto the HTTP
    // server and, if configured, a parallel HTTPS/WSS server enforcing
    // TLS 1.2+ with ChaCha20-Poly1305 + X25519 prioritized for low-spec
    // clients (e.g. PSP) without breaking existing HTTP LAN clients.
    const tlsCfg = (config && config.server && config.server.tls) || {};
    const tlsCertPath = process.env.TLS_CERT || tlsCfg.cert || '';
    const tlsKeyPath = process.env.TLS_KEY || tlsCfg.key || '';
    const tlsPort = Number(process.env.TLS_PORT || tlsCfg.port || 0);
    const tlsEnabled = Boolean(tlsCertPath && tlsKeyPath && tlsPort > 0);
    const server = http.createServer(app);
    const tlsServer = tlsEnabled
      ? require('https').createServer({
          cert: fs.readFileSync(tlsCertPath),
          key: fs.readFileSync(tlsKeyPath),
          minVersion: 'TLSv1.2',
          honorCipherOrder: true,
          ciphers: [
            'TLS_CHACHA20_POLY1305_SHA256',
            'TLS_AES_128_GCM_SHA256',
            'ECDHE-ECDSA-CHACHA20-POLY1305',
            'ECDHE-RSA-CHACHA20-POLY1305',
            'ECDHE-ECDSA-AES128-GCM-SHA256',
            'ECDHE-RSA-AES128-GCM-SHA256',
          ].join(':'),
          ecdhCurve: 'X25519:prime256v1',
        }, app)
      : null;
    brokerRef = setupBroker({
      server, tlsServer, app, config, dataPath: DATA_PATH, search, reshuffle, incrementDisplayCount,
      imageCache, prefetcher, prefetchVariant,
      getAnimationDurationMs: (id) => videoTranscoder.animationDurationMs(id),
      expandBlockedTags: (tags) => expander.expandAll(tags),
    });
    server.listen(PORT, HOST, () => {
      console.log(`Server running on http://${HOST}:${PORT}`);
      // Scene producers (server.scenes, off by default): one supervised
      // Chromium per configured stream, publishing WHIP into mediamtx.
      // Started after listen so /scenes/producer.html is reachable.
      sceneProducer.start();
    });
    if (tlsServer) {
      tlsServer.listen(tlsPort, HOST, () => {
        console.log(`TLS server running on https://${HOST}:${tlsPort}`);
      });
    }
  } catch (err) {
    console.error("Initialization error:", err);
  }
})();


// Express Routes

// Library writes. Privileged: rpcToken only.
function requireIngest(req, res, next) {
  const t = req.query.token || req.headers['x-roboframe-token'] || '';
  if (!RPC_TOKEN || t !== RPC_TOKEN) return res.status(401).send('Unauthorized: invalid or missing token');
  if (!ingestRef || !ingestedRef) return res.status(503).send('Ingest not enabled or not ready');
  next();
}

function ingestRoute(handler) {
  return async (req, res) => {
    try {
      res.json(await handler(req.body || {}));
    } catch (err) {
      console.error(`[ingest] ${err.message}`);
      res.status(err instanceof IngestError ? 400 : 500).send(err.message);
    }
  };
}

app.post('/ingest/check', requireIngest, ingestRoute((body) => ingestRef.check(body.ids || [])));

app.post('/ingest', requireIngest, ingestRoute(async ({ items, refresh = true }) => {
  const added = await ingestRef.add(items);
  await ingestedRef(added.newPostIds, refresh);
  console.log(`[ingest] ${added.posts} posts, ${added.paths} paths added`);
  return { posts: added.posts, paths: added.paths };
}));

app.get('/get', (req, res) => {
  processRequestV2(req, res).catch((err) => {
    console.error('Unhandled /get error:', err);
    if (!res.headersSent) res.status(500).end();
  });
});

// Recent request history endpoint — returns an HTML page grouped by display,
// loading thumbnails from /get on the client side. Each display shows its
// HISTORY_VISIBLE most-recent posts up front; the rest stay behind an expand
// button so the page doesn't fire every thumbnail fetch at once.
const HISTORY_VISIBLE = 10;
app.get('/history', (req, res) => {
  const groups = history.listGroups();
  const token = req.query.token || req.headers['x-roboframe-token'] || '';
  const lowmem = Number(req.query.lowmem) === 1 ? 1 : 0;
  res.render('history', { groups, visible: HISTORY_VISIBLE, token, lowmem });
});

// Library browser — a search box over a contact-sheet grid. All the work is
// client-side against /search, /count and /get; this route only hands the page
// the token it was called with so its own fetches stay authenticated.
const BROWSE_PAGE = 60;
app.get('/browse', (req, res) => {
  const token = req.query.token || req.headers['x-roboframe-token'] || '';
  const lowmem = Number(req.query.lowmem) === 1 ? 1 : 0;
  res.render('browse', { token, lowmem, pageSize: BROWSE_PAGE });
});

// JSON variant of /history for non-browser clients (e.g. the Spatial Stash
// visionOS app) that want to render their own history UI. `history` is the
// same deduped, newest-first rolling window as before (id + ext per entry,
// so clients can tell images from videos without a second round-trip).
// `groups` mirrors /history's per-display sections ({ deviceId, posts })
// so a client can render the same "which display showed what" breakdown
// the HTML page does — unlike `history`, a post shown on two displays
// appears once per group instead of being deduped away.
app.get('/history.json', (req, res) => {
  res.json({ history: history.listJson(), groups: history.listGroups() });
});

// This endpoint allows the user to send a post ID to insert it into history as the newest item
// It looks up the file extension from DuckDB
app.get('/addtohistory', (req, res) => {
  const postId = Number(req.query.id) || 0;

  if (!postId) {
    return res.status(400).send('Missing post ID');
  }

  // Query DuckDB for the post to get the file extension
  db.all(
    "SELECT file_ext FROM file_db.posts WHERE _id = ? LIMIT 1;",
    [postId],
    (err, rows) => {
      if (err) {
        console.error(`DuckDB error: ${err.message}`);
        return res.status(500).send('Database error');
      }
      if (!rows.length) {
        return res.status(404).send('Post not found');
      }

      const postExt = rows[0].file_ext;

      history.addEntry({
        id: postId,
        ext: postExt,
        deviceId: req.query.deviceId ? String(req.query.deviceId) : '',
      });

      return res.status(200).send('Post added to history');
    }
  );
});

// Debugging helper: total number of posts matching a query string. Reuses
// the same parseQuery as /search so syntax stays in sync.
//
//   q=    raw query (see lib/parseQuery.js for the syntax)
//   list= join the server-side tag list at index N (combined with q). When
//         omitted, defaults to the active global list index in shared-tag
//         mode, or list 0 otherwise.
app.get('/count', async (req, res) => {
  if (!searchRef) return res.status(503).send('Search not ready');

  const parts = [];
  // `list=` joins the server-side tag list at that index. When omitted, fall
  // back to what the displays are currently showing: in shared-tag mode that's
  // the active global list index; otherwise list 0.
  const listParam = req.query.list;
  const listOmitted = listParam === undefined || listParam === '';
  let listIdx;
  if (listOmitted) {
    const sharedOn = brokerRef && brokerRef.getSharedTags && brokerRef.getSharedTags();
    listIdx = sharedOn && brokerRef.orchestrator
      ? Number(brokerRef.orchestrator.getActiveTagsList())
      : 0;
  } else {
    listIdx = Number(listParam);
  }
  if (Number.isInteger(listIdx) && listIdx >= 0 && brokerRef) {
    const lists = brokerRef.getTagLists() || [];
    if (Array.isArray(lists[listIdx])) parts.push(...lists[listIdx]);
  }
  if (req.query.q) parts.push(String(req.query.q));

  const q = parts.filter(Boolean).join(' ');
  try {
    const n = await searchRef.runCount({ q });
    res.json({ count: n });
  } catch (err) {
    console.error(`count error: ${err.message}`);
    res.status(500).send('Count failed');
  }
});

// Paging position for /search, in the two shapes runSearch understands.
//
//   "dc,rank[,seed]"  the random deck's (display_count, rank) tuple plus the
//              caller's ordering seed — what `nextCursor` carries in the
//              default random order, so a client walking a multi-page result
//              feeds it straight back.
//   "N"        a bare number: the row offset for `order:id|score|score_asc`,
//              and in random order a seed — the page opens on the caller's
//              own permutation of the least-seen tier, the seeding trick a
//              one-shot client uses to land on an arbitrary window (and the
//              same one every orchestrator channel uses).
function parseSearchCursor(raw) {
  if (raw === undefined || raw === null || raw === '') return null;
  const str = String(raw);
  if (str.includes(',')) {
    const [dcStr, rankStr, seedStr] = str.split(',');
    const dc = Number(dcStr);
    const rank = Number(rankStr);
    if (!Number.isFinite(dc) || !Number.isFinite(rank)) return null;
    const cursor = { dc: Math.max(0, Math.floor(dc)), rank, offset: 0 };
    const seed = Number(seedStr);
    if (seedStr !== undefined && Number.isFinite(seed)) cursor.seed = seed;
    return cursor;
  }
  const n = Number(str);
  if (!Number.isFinite(n)) return null;
  return { seed: n, offset: Math.max(0, Math.floor(n)) };
}

// Run a query string through the same search layer the orchestrator uses.
//
//   q=      raw query (see lib/parseQuery.js for the syntax)
//   limit=  page size override
//   cursor= paging position. In the default random order this is a bare
//           number — a seed for the caller's own ordering of the deck: the
//           page opens on that permutation of the least-seen tier, the same
//           seeding trick each orchestrator channel uses so two displays
//           coming up together don't both get the deck's head. A
//           fresh random float per call is how a one-shot client (e.g. an iOS
//           Shortcut building a grid) gets an arbitrary window of N distinct
//           posts in one request. For `order:id|score|score_asc` it's the
//           row offset instead. Feed `nextCursor` back for the next page as
//           `dc,rank,seed` (random order) or a bare offset (deterministic
//           order) — see parseSearchCursor.
//   list=   join the server-side tag list at index N (combined with q). When
//           omitted, defaults to the active global list index in shared-tag
//           mode, or list 0 otherwise.
//
// Unlike /random this deliberately ignores the blocklist and never bumps
// display_count: it's a plain view of the library, not a slideshow pick.
app.get('/search', async (req, res) => {
  if (!searchRef) return res.status(503).send('Search not ready');

  const parts = [];
  // `list=` joins the server-side tag list at that index. When omitted, fall
  // back to what the displays are currently showing: in shared-tag mode that's
  // the active global list index; otherwise list 0.
  const listParam = req.query.list;
  const listOmitted = listParam === undefined || listParam === '';
  let listIdx;
  if (listOmitted) {
    const sharedOn = brokerRef && brokerRef.getSharedTags && brokerRef.getSharedTags();
    listIdx = sharedOn && brokerRef.orchestrator
      ? Number(brokerRef.orchestrator.getActiveTagsList())
      : 0;
  } else {
    listIdx = Number(listParam);
  }
  if (Number.isInteger(listIdx) && listIdx >= 0 && brokerRef) {
    const lists = brokerRef.getTagLists() || [];
    if (Array.isArray(lists[listIdx])) parts.push(...lists[listIdx]);
  }
  if (req.query.q) parts.push(String(req.query.q));

  const q = parts.filter(Boolean).join(' ');
  const limitRaw = Number(req.query.limit);
  // parseQuery already defaults to 40 and honors `limit:N` inside `q`; only
  // pass an override when the caller set `?limit=` explicitly.
  const limit = Number.isFinite(limitRaw) && limitRaw > 0 ? limitRaw : undefined;
  const cursor = parseSearchCursor(req.query.cursor);
  try {
    // Wrap a short page around the deck's end so a client seeding `cursor`
    // with a random float always gets a full page (see runSearch).
    const value = await searchRef.runSearch({ q, limit, cursor, wrap: true });
    res.type('application/json').send(JSON.stringify(value, (_k, v) => (typeof v === 'bigint' ? v.toString() : v)));
  } catch (err) {
    console.error(`search error: ${err.message}`);
    res.status(500).send('Search failed');
  }
});

// Pick one genuinely-random post matching a query and serve it. Built for
// scheduled clients (e.g. an iOS Shortcut that sets a wallpaper).
//
//   q=     raw query (same syntax as /search)
//   list=N join the server-side tag list at index N (combined with q). When
//          omitted, defaults to the active global list index in shared-tag
//          mode, or list 0 otherwise.
//   ratio= bare aspect ratio (width/height); expanded by the same ±window
//          the kiosks use into a `ratio:lo..hi` clause. Special case:
//          `wallpaper=1&ratio=1` instead returns the best-fitting post (by
//          closeness to the canvas aspect width/height) out of a random
//          least-seen chunk — no hard window, ignores ratioWindow — so a
//          9:16 library favours its best fits while still rotating through
//          the whole set least-seen-first.
//   order= `random` for independent uniform draws (with replacement);
//          anything else (default) walks the shared random_ranks deck
//          least-seen-first and bumps the view count, so repeated calls
//          shuffle through the library without replacement — better spread
//          for a scheduled wallpaper.
//   convert/bright/width/height/lowmem/gif  passthrough to the variant pipeline
//   wallpaper=1 compose onto a width×height canvas (see /get) — for setting a
//          device wallpaper / lock screen of a fixed resolution. Also
//          excludes video posts (any video file_ext) — a wallpaper target
//          can't play video, so there's no point drawing one into the pick.
//   exclude= comma-separated tags to exclude, additive to any `-tag` terms
//          already in `q` (e.g. `exclude=animated` to skip animated posts).
//   json=1 return { id, ext } instead of the image bytes
app.get('/random', async (req, res) => {
  if (!searchRef) return res.status(503).send('Search not ready');

  const parts = [];
  // `list=` joins the server-side tag list at that index. When omitted, fall
  // back to what the displays are currently showing: in shared-tag mode that's
  // the active global list index; otherwise list 0. This way a bare /random
  // (e.g. an iOS Shortcut with no list param) tracks the slideshow's selection
  // instead of failing on an empty/NaN index.
  const listParam = req.query.list;
  const listOmitted = listParam === undefined || listParam === '';
  let listIdx;
  if (listOmitted) {
    const sharedOn = brokerRef && brokerRef.getSharedTags && brokerRef.getSharedTags();
    listIdx = sharedOn && brokerRef.orchestrator
      ? Number(brokerRef.orchestrator.getActiveTagsList())
      : 0;
  } else {
    listIdx = Number(listParam);
  }
  if (Number.isInteger(listIdx) && listIdx >= 0 && brokerRef) {
    const lists = brokerRef.getTagLists() || [];
    if (Array.isArray(lists[listIdx])) parts.push(...lists[listIdx]);
  }
  if (req.query.q) parts.push(String(req.query.q));

  if (req.query.exclude) {
    for (const tag of String(req.query.exclude).split(',').map((t) => t.trim()).filter(Boolean)) {
      parts.push(`-${tag}`);
    }
  }

  const ratio = Number(req.query.ratio);
  const wantWallpaper = Number(req.query.wallpaper) === 1;
  const canvasW = Number(req.query.width) || 0;
  const canvasH = Number(req.query.height) || 0;

  // A wallpaper target can't play video — skip video posts by extension.
  if (wantWallpaper) parts.push(...[...VIDEO_EXTS].map((ext) => `-file_ext:${ext}`));

  // `wallpaper=1&ratio=1` is the fit-bias toggle: soft-prefer posts whose
  // aspect is closest to the wallpaper canvas (width/height), with no hard
  // `ratio:` window and ignoring the configured ratioWindow. A bare `ratio=1`
  // (no wallpaper) keeps its literal meaning — a square (1.0) target with the
  // usual ±window, for a photo frame.
  let ratioOrder = null;
  if (wantWallpaper && ratio === 1 && canvasW > 0 && canvasH > 0) {
    ratioOrder = canvasW / canvasH;
  } else if (Number.isFinite(ratio) && ratio > 0) {
    const rawW = brokerRef ? Number(brokerRef.getRatioWindow()) : 0.15;
    const w = Number.isFinite(rawW) && rawW > 0 && rawW < 1 ? rawW : 0.15;
    parts.push(`ratio:${(ratio * (1 - w)).toFixed(2)}..${(ratio * (1 + w)).toFixed(2)}`);
  }

  const q = parts.filter(Boolean).join(' ');

  // Apply the server-side blocklist in SQL — additive to any `-tag`
  // exclusions in `q` — so a one-shot client gets the same filtering the
  // slideshow's queue does without having to enforce it itself.
  const blockedIds = brokerRef ? brokerRef.getBlockedPosts() : [];
  const blockedTags = brokerRef ? brokerRef.getBlockedTags() : [];

  const pureRandom = String(req.query.order) === 'random';

  try {
    const row = pureRandom
      ? await searchRef.runRandomOne({ q, blockedIds, blockedTags, ratioOrder })
      : await searchRef.runRankedRandomOne({ q, blockedIds, blockedTags, ratioOrder });
    if (!row) return res.status(404).send('No matching post');
    const id = Number(row._id);

    // Advance the shared deck so the next ranked call picks a different post.
    // Awaited (not fire-and-forget) so the bump commits before this response
    // returns — otherwise a client firing the next pick the moment it gets
    // the image can re-draw this post off a deck that hasn't recorded it yet.
    // Skipped for pure-random draws, which intentionally ignore view counts.
    if (!pureRandom && incrementDisplayCountRef) await incrementDisplayCountRef(id);

    if (Number(req.query.json) === 1) {
      const ext = path.extname(row.path || '').slice(1).toLowerCase();
      return res.json({ id, ext });
    }

    // Hand off to the same id-based delivery path /get uses, so videos
    // stream and images flow through the variant cache + prefetch sharing.
    // Express's req.query is a getter that re-parses req.url on each access,
    // so the id has to go on the URL — a property assignment wouldn't survive.
    req.url += (req.url.includes('?') ? '&' : '?') + 'id=' + id;
    return processRequestV2(req, res);
  } catch (err) {
    console.error(`random error: ${err.message}`);
    if (!res.headersSent) res.status(500).send('Random selection failed');
  }
});

// Memory snapshot for tracking footprint over days: Node's own counters, the
// variant cache, and DuckDB's per-tag usage (buffer pool vs. in-memory tables
// vs. spill). Token-gated like the rest of the API. Also logged periodically
// (MEMORY_LOG_INTERVAL_MS, 0 disables) so the trend survives in the service log.
async function memorySnapshot() {
  const mb = (n) => Math.round(n / 1048576);
  const mu = process.memoryUsage();
  const snap = {
    uptimeSec: Math.round(process.uptime()),
    node: { rssMB: mb(mu.rss), heapUsedMB: mb(mu.heapUsed), externalMB: mb(mu.external), arrayBuffersMB: mb(mu.arrayBuffers) },
    imageCache: (() => { const s = imageCache.stats(); return { ...s, mb: mb(s.bytes), maxMB: mb(s.maxBytes) }; })(),
    duckdbLimit: DUCKDB_MEMORY_LIMIT,
  };
  try {
    const rows = await allAsync('SELECT tag, memory_usage_bytes AS mem, temporary_storage_bytes AS tmp FROM duckdb_memory() ORDER BY mem DESC;');
    snap.duckdb = rows
      .map((r) => ({ tag: r.tag, memMB: mb(Number(r.mem)), spillMB: mb(Number(r.tmp)) }))
      .filter((r) => r.memMB || r.spillMB);
  } catch (err) {
    snap.duckdbError = err.message;
  }
  return snap;
}

app.get('/debug/memory', async (_req, res) => {
  res.json(await memorySnapshot());
});

const MEMORY_LOG_INTERVAL_MS = pickEnv('MEMORY_LOG_INTERVAL_MS', srv.memoryLogIntervalMs, 600000, { type: 'number' });
if (MEMORY_LOG_INTERVAL_MS > 0) {
  setInterval(async () => {
    try {
      const s = await memorySnapshot();
      const d = (s.duckdb || []).map((r) => `${r.tag}=${r.memMB}M${r.spillMB ? `+${r.spillMB}M spill` : ''}`).join(' ');
      console.log(`[mem] rss=${s.node.rssMB}M heap=${s.node.heapUsedMB}M ext=${s.node.externalMB}M imageCache=${s.imageCache.mb}M/${s.imageCache.entries} duckdb: ${d}`);
    } catch (err) {
      console.error(`[mem] snapshot failed: ${err.message}`);
    }
  }, MEMORY_LOG_INTERVAL_MS).unref();
}

// Debugging helper: full DuckDB row for a post (joined with its file path).
// Token-gated like the rest of the image API. Returns JSON.
app.get('/post', (req, res) => {
  const postId = Number(req.query.id) || 0;
  if (!postId) return res.status(400).send('Missing post ID');

  db.all(
    "SELECT posts.*, p.path FROM file_db.posts LEFT JOIN file_db.posts_paths p ON p._id = posts._id WHERE posts._id = ? LIMIT 1;",
    [postId],
    (err, rows) => {
      if (err) {
        console.error(`DuckDB error: ${err.message}`);
        return res.status(500).send('Database error');
      }
      if (!rows.length) return res.status(404).send('Post not found');
      // DuckDB returns BIGINT columns as JS BigInt, which JSON.stringify rejects.
      res.type('application/json').send(JSON.stringify(rows[0], (_k, v) => (typeof v === 'bigint' ? v.toString() : v)));
    }
  );
});

app.get('/save', async (req, res) => {
  const postId = req.query.id;

  if (!postId) {
    return res.status(400).send('Missing post ID');
  }

  console.log(`Saving post ID: ${postId}`);

  // Local-only: resolve the file via its recorded posts_paths entry. No remote
  // fetches, ever, and no path reconstruction — the archive can span volumes,
  // so the stored absolute path is the only authority for where a file lives.
  const row = await lookupPostPath(postId);
  const sourcePath = row && resolveFilePath(row.path);
  if (!sourcePath) {
    return res.status(404).send('File not found');
  }

  // Mirror the file's real extension (e.g. .jxl), not a request hint.
  const saveExt = path.extname(sourcePath).slice(1).toLowerCase() || 'bin';
  const saveFilePath = path.join(SAVE_PATH, `${postId}.${saveExt}`);
  fs.copyFile(sourcePath, saveFilePath, (err) => {
    if (err) {
      console.error('Error saving file:', err);
      if (!res.headersSent) return res.status(500).send('Error saving the file');
      return;
    }
    console.log(`File saved successfully to ${saveFilePath}`);
    return res.status(200).send('File saved successfully');
  });
});

// Pick a random .htm/.html file from CUSTOM_PAGES_PATH and serve it inline.
// The kiosk's P key loads this in a fullscreen iframe and cache-busts the
// request so each toggle yields a fresh random choice. Pages are served
// straight from disk (no template processing) — anything they need
// (images, scripts, fonts) must be inlined or absolute URLs.
app.get('/custom_page', (req, res) => {
  fs.readdir(CUSTOM_PAGES_PATH, (err, entries) => {
    if (err) {
      if (err.code === 'ENOENT') return res.status(404).send('Custom pages folder not configured');
      console.error(`custom_page readdir failed: ${err.message}`);
      return res.status(500).send('Failed to list custom pages');
    }
    const candidates = entries.filter((n) => /\.(html?|HTML?)$/.test(n));
    if (!candidates.length) return res.status(404).send('No custom pages available');
    const pick = candidates[Math.floor(Math.random() * candidates.length)];
    res.setHeader('Cache-Control', 'no-store');
    res.setHeader('Content-Type', 'text/html; charset=utf-8');
    res.sendFile(path.join(CUSTOM_PAGES_PATH, pick), (sendErr) => {
      if (sendErr && !res.headersSent) {
        console.error(`custom_page sendFile failed: ${sendErr.message}`);
        res.status(500).send('Failed to send custom page');
      }
    });
  });
});
