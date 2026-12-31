'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('fs');
const os = require('os');
const path = require('path');
const { execFileSync } = require('child_process');
const { PassThrough } = require('stream');
const { createJxlFrames, outputRate } = require('../lib/jxlFrames');
const { createVideoTranscoder } = require('../lib/videoTranscode');

const quietLog = { log() {}, warn() {}, error() {} };
const tmpDir = () => fs.mkdtempSync(path.join(os.tmpdir(), 'rf-jxl-'));

function fakeRes() {
    const res = new PassThrough();
    res.setHeader = () => {};
    res.chunks = [];
    res.on('data', (d) => res.chunks.push(d));
    return res;
}

// An animated JXL from ffmpeg's lavfi source, or null without the tools.
function makeJxl(dir, name, source, extra = []) {
    const out = path.join(dir, `${name}.jxl`);
    const apng = path.join(dir, `${name}.png`);
    try {
        execFileSync('ffmpeg', ['-loglevel', 'error', '-f', 'lavfi', '-i', source, ...extra, '-f', 'apng', apng], { stdio: 'ignore' });
        execFileSync('cjxl', [apng, out, '-d', '1', '-e', '1'], { stdio: 'ignore' });
        return out;
    } catch {
        return null;
    }
}

async function setup(t, options = {}) {
    const dir = tmpDir();
    const jxlFrames = createJxlFrames({ log: quietLog, threads: 2 });
    const transcoder = createVideoTranscoder({ cachePath: dir, jxlFrames, log: quietLog, ...options });
    if (!await jxlFrames.available() || !await transcoder.available()) {
        t.skip('needs libjxl headers, a compiler and ffmpeg');
        return null;
    }
    return { dir, jxlFrames, transcoder };
}

function probeVideo(file) {
    const s = JSON.parse(execFileSync('ffprobe', ['-v', 'error', '-count_frames', '-show_entries',
        'stream=width,height,nb_read_frames:format=duration', '-of', 'json', file]));
    return { ...s.streams[0], frames: Number(s.streams[0].nb_read_frames), duration: Number(s.format.duration) };
}

test('outputRate keeps an animation at its own rate, within bounds', () => {
    const rate = (rateNum, rateDen, cap) => outputRate({ rateNum, rateDen }, cap);
    assert.deepEqual(rate(30, 1, 30), { num: 30, den: 1 });
    assert.deepEqual(rate(1000, 33, 30), { num: 1000, den: 33 }, '33 ms frames pass a 30 fps cap');
    assert.deepEqual(rate(60, 1, 30), { num: 30, den: 1 });
    assert.deepEqual(rate(100, 1, 0), { num: 60, den: 1 }, 'uncapped still has a ceiling');
    assert.deepEqual(rate(10, 1, 30), { num: 20, den: 1 }, 'a slow one is multiplied, frames staying on ticks');
    assert.deepEqual(rate(1, 4, 30), { num: 60, den: 4 }, 'one frame in 4 s');
    assert.deepEqual(rate(10, 1, 12), { num: 12, den: 1 }, 'never past the cap');
    assert.deepEqual(rate(0, 1, 30), { num: 30, den: 1 });
});

test('probe tells an animation from a still and knows its length', async (t) => {
    const env = await setup(t);
    if (!env) return;
    const anim = makeJxl(env.dir, 'anim', 'testsrc2=size=160x90:rate=10:duration=2');
    const still = makeJxl(env.dir, 'still', 'testsrc2=size=160x90', ['-frames:v', '1']);
    if (!anim || !still) return t.skip('needs cjxl');
    const info = await env.jxlFrames.probe(anim);
    assert.equal(info.animated, true);
    assert.equal(info.frames, 20);
    assert.ok(Math.abs(info.duration - 2) < 0.05);
    assert.equal(info.rateNum / info.rateDen, 10);
    assert.equal(await env.transcoder.isAnimation(1, anim), true);
    assert.equal(env.transcoder.animationDurationMs(1), 2000);
    assert.equal(await env.transcoder.isAnimation(2, still), false);
    assert.equal(env.transcoder.animationDurationMs(2), 0);
    assert.equal(await env.transcoder.isAnimation(3, '/x/post.webm'), null);
    const junk = path.join(env.dir, 'junk.jxl');
    fs.writeFileSync(junk, 'not a jxl');
    assert.equal(await env.transcoder.isAnimation(4, junk), null, 'left to djxl');
});

test('an animated JXL streams before it is finished, then replays from the cache', async (t) => {
    const env = await setup(t);
    if (!env) return;
    const src = makeJxl(env.dir, 'long', 'testsrc2=size=800x600:rate=30:duration=8');
    if (!src) return t.skip('needs cjxl');
    const res = fakeRes();
    let runningAtFirstByte = null;
    res.once('data', () => { runningAtFirstByte = env.transcoder.stats().encodes.length; });
    assert.equal(await env.transcoder.stream({}, res, 5, src, 720, 30, 1, 0, { patient: true }), true);
    assert.equal(runningAtFirstByte, 1, 'the first bytes came while the encode was running');
    const cached = env.transcoder.cachedFile(5, 720, 30);
    const v = probeVideo(cached);
    assert.deepEqual([v.width, v.height], [800, 600]);
    assert.ok(Math.abs(v.duration - 8) < 0.2, `duration ${v.duration}`);
    assert.deepEqual(Buffer.concat(res.chunks), fs.readFileSync(cached));
});

test('frames keep their own durations', async (t) => {
    const env = await setup(t);
    if (!env) return;
    // Three frames, starting at 0, 0.2 and 1.2 s, the last one held 0.3 s.
    const src = makeJxl(env.dir, 'vfr', "color=red:size=64x64:rate=10:duration=1.5,geq=r='if(lt(T,0.2),250,0)':g='if(between(T,0.15,1.15),250,0)':b='if(gte(T,1.15),250,0)',format=rgb24,mpdecimate", ['-fps_mode', 'vfr']);
    if (!src) return t.skip('needs cjxl');
    const info = await env.jxlFrames.probe(src);
    if (info.frames !== 3) return t.skip(`ffmpeg wrote ${info.frames} frames`);
    const decoder = await env.jxlFrames.decode(src, { rate: { num: 10, den: 1 } });
    const chunks = [];
    decoder.stdout.on('data', (c) => chunks.push(c));
    assert.equal(await new Promise((r) => decoder.on('close', r)), 0);
    const raw = Buffer.concat(chunks);
    const size = 64 * 64 * 3;
    const shown = [];
    for (let at = 0; at < raw.length; at += size) {
        const [r, g, b] = raw.subarray(at, at + 3);
        shown.push(r > 128 ? 'r' : g > 128 ? 'g' : b > 128 ? 'b' : '?');
    }
    assert.match(shown.join(''), /^rrg{10}b+$/);
});

test('a short animation repeats and a long one is trimmed inside the encode', async (t) => {
    const env = await setup(t);
    if (!env) return;
    const src = makeJxl(env.dir, 'short', 'testsrc2=size=160x90:rate=10:duration=1');
    if (!src) return t.skip('needs cjxl');
    const plays = await env.transcoder.playsFor(6, src, 5);
    assert.equal(plays, 5);
    await env.transcoder.stream({}, fakeRes(), 6, src, 720, 30, plays, 5, { patient: true });
    assert.ok(Math.abs(probeVideo(env.transcoder.cachedFile(6, 720, 30, 5, 5)).duration - 5) < 0.1);
    await env.transcoder.stream({}, fakeRes(), 6, src, 720, 30, 5, 2, { patient: true });
    assert.ok(Math.abs(probeVideo(env.transcoder.cachedFile(6, 720, 30, 5, 2)).duration - 2) < 0.1);
});

test('MJPEG and HLS take an animated JXL too', async (t) => {
    const env = await setup(t);
    if (!env) return;
    const src = makeJxl(env.dir, 'both', 'testsrc2=size=640x360:rate=30:duration=4');
    if (!src) return t.skip('needs cjxl');
    const mjpeg = await env.transcoder.mjpeg(7, src, { w: 480, h: 272, fps: 12, sec: 3 });
    const m = probeVideo(mjpeg);
    assert.equal(m.frames, 36);
    assert.deepEqual([m.width, m.height], [480, 270]);
    const dir = await env.transcoder.hls(7, src, 720, 30);
    assert.ok(fs.existsSync(path.join(dir, 'seg_000.m4s')));
    while (env.transcoder.stats().active) await new Promise((r) => setTimeout(r, 50));
    assert.match(fs.readFileSync(path.join(dir, 'index.m3u8'), 'utf8'), /ENDLIST/);
});

test('a decoder that dies halfway fails the encode instead of caching a cut clip', async (t) => {
    const env = await setup(t);
    if (!env) return;
    const src = makeJxl(env.dir, 'whole', 'testsrc2=size=640x360:rate=30:duration=4');
    if (!src) return t.skip('needs cjxl');
    assert.equal(await env.transcoder.isAnimation(8, src), true);
    fs.truncateSync(src, Math.floor(fs.statSync(src).size / 2));
    await env.transcoder.stream({}, fakeRes(), 8, src, 720, 30, 1, 0, { patient: true });
    assert.equal(env.transcoder.cachedFile(8, 720, 30), null);
    assert.equal(env.transcoder.stats().active, 0);
    // Nothing decodable at all: false, so the caller can answer another way.
    fs.truncateSync(src, 200);
    assert.equal(await env.transcoder.stream({}, fakeRes(), 8, src, 720, 30, 1, 0, { patient: true }), false);
});

test('a warmed animation gives its slot to a viewer; a patient viewer waits for one', async (t) => {
    const env = await setup(t, { maxConcurrent: 1 });
    if (!env) return;
    const src = makeJxl(env.dir, 'warm', 'testsrc2=size=640x480:rate=30:duration=6');
    if (!src) return t.skip('needs cjxl');
    const { transcoder } = env;
    const warmed = transcoder.warm(10, src, 720, 30);
    while (!transcoder.stats().active) await new Promise((r) => setTimeout(r, 5));
    const first = transcoder.stream({}, fakeRes(), 11, src, 720, 30, 1, 0, { patient: true });
    const second = transcoder.stream({}, fakeRes(), 12, src, 720, 30, 1, 0, { patient: true });
    await warmed;
    assert.equal(transcoder.cachedFile(10, 720, 30), null, 'preempted');
    assert.deepEqual(await Promise.all([first, second]), [true, true]);
    await transcoder.warm(10, src, 720, 30);
    assert.ok(transcoder.cachedFile(10, 720, 30));
    assert.equal(transcoder.stats().active, 0);
});

test('without a compiler or a binary everything is left to djxl', async () => {
    const jxlFrames = createJxlFrames({ binaryPath: '/nonexistent/jxlframes', log: quietLog });
    assert.equal(await jxlFrames.available(), false);
    assert.equal(await jxlFrames.probe('/x.jxl'), null);
});
