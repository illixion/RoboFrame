'use strict';

// Frame-by-frame decoding of animated JPEG XL, for the video encoder.
//
// The decoder is a small libjxl program, `native/jxlframes.cc`. It is compiled
// the first time it's needed and again whenever the source is newer or the
// binary no longer runs (a libjxl upgrade changes the library it links), so a
// deploy or an upgrade needs no extra step. That takes a C++ compiler,
// pkg-config and libjxl's headers. Without them `probe` resolves null for
// everything and the server uses djxl, which works but decodes a whole
// animation before giving any of it out.

const fs = require('fs');
const os = require('os');
const path = require('path');
const { execFile, spawn } = require('child_process');

const SOURCE = path.join(__dirname, '..', 'native', 'jxlframes.cc');
const BINARY = path.join(__dirname, '..', 'native', 'build', 'jxlframes');

// Output rates. Below the minimum a rate is multiplied up: the encoder cuts a
// fragment every 60 frames, so a slow animation would otherwise take many
// seconds to put out its first one. The maximum applies when the client sets none.
const MIN_RATE = 15;
const MAX_RATE = 60;

function run(file, args) {
  return new Promise((resolve) => {
    execFile(file, args, { maxBuffer: 1024 * 1024 }, (err, stdout, stderr) => {
      resolve({ ok: !err, stdout, stderr: stderr || (err ? err.message : '') });
    });
  });
}

// The constant rate to decode an animation at: its own where that is within
// bounds, so every frame keeps its exact timing. The cap has the same 1 fps
// tolerance as a video's: 33 ms frames are 30.3 fps, and pass as 30.
function outputRate(info, maxFps = 0) {
  const cap = maxFps > 0 ? maxFps : MAX_RATE;
  let { rateNum: num, rateDen: den } = info;
  if (!(num > 0 && den > 0) || num / den > cap + 1) return { num: cap, den: 1 };
  const floor = Math.min(MIN_RATE, cap);
  if (num / den < floor) {
    const times = Math.ceil((floor * den) / num);
    if ((num * times) / den > cap + 1) return { num: cap, den: 1 };
    num *= times;
  }
  return { num, den };
}

function createJxlFrames({ binaryPath = '', threads = 0, compiler = 'c++', log = console } = {}) {
  const threadCount = threads > 0 ? threads : Math.max(1, Math.floor(os.cpus().length / 2));
  let ready = null;

  // Usage goes to exit code 2, so anything else means it can't start.
  function runs(binary) {
    return new Promise((resolve) => {
      const p = spawn(binary, [], { stdio: 'ignore' });
      p.on('error', () => resolve(false));
      p.on('close', (code) => resolve(code === 2));
    });
  }

  async function build() {
    if (binaryPath) return (await runs(binaryPath)) ? binaryPath : null;
    try {
      if (fs.statSync(BINARY).mtimeMs >= fs.statSync(SOURCE).mtimeMs && await runs(BINARY)) return BINARY;
    } catch { /* not built yet */ }
    const flags = await run('pkg-config', ['--cflags', '--libs', 'libjxl', 'libjxl_threads']);
    if (!flags.ok) {
      log.warn(`jxlframes: libjxl headers not found (${flags.stderr.trim().split('\n')[0]})`);
      return null;
    }
    const temp = `${BINARY}.${process.pid}`;
    fs.mkdirSync(path.dirname(BINARY), { recursive: true });
    const built = await run(compiler, ['-std=c++17', '-O2', '-o', temp, SOURCE, ...flags.stdout.trim().split(/\s+/)]);
    if (!built.ok || !await runs(temp)) {
      fs.rmSync(temp, { force: true });
      log.warn(`jxlframes: build failed: ${built.stderr.trim().slice(0, 500)}`);
      return null;
    }
    fs.renameSync(temp, BINARY);
    log.log('jxlframes: built');
    return BINARY;
  }

  function binary() {
    if (!ready) {
      ready = build().catch((err) => {
        log.warn(`jxlframes: ${err.message}`);
        return null;
      }).then((found) => {
        if (!found) log.warn('jxlframes: unavailable; animated JPEG XL goes through djxl, which cannot stream');
        return found;
      });
    }
    return ready;
  }

  // { animated, width, height, frames, duration (s), rateNum, rateDen }, or
  // null when the decoder is unavailable or can't read the file.
  async function probe(filePath) {
    const bin = await binary();
    if (!bin) return null;
    const { ok, stdout } = await run(bin, ['probe', filePath]);
    if (!ok) return null;
    try { return JSON.parse(stdout); } catch { return null; }
  }

  // Start decoding to raw rgb24 on stdout. Only after a `probe` of the file.
  async function decode(filePath, { rate, plays = 1, maxSec = 0 }) {
    const maxFrames = maxSec > 0 ? Math.ceil((maxSec * rate.num) / rate.den) : 0;
    return spawn(await binary(), [
      'frames', filePath, `${rate.num}/${rate.den}`, String(plays), String(maxFrames), String(threadCount),
    ], { stdio: ['ignore', 'pipe', 'pipe'] });
  }

  return { available: async () => Boolean(await binary()), probe, decode };
}

module.exports = { createJxlFrames, outputRate };
