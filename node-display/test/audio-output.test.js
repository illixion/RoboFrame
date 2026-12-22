'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const { audioNeedsPanel } = require('../AudioOutput');

const needsPanel = (error, stdout) => new Promise((resolve) => {
    audioNeedsPanel(resolve, (cmd, args, opts, cb) => cb(error, stdout));
});

test('an analog default plays with the panel off', async () => {
    assert.equal(await needsPanel(null, "Card default 'Headphones'/'bcm2835 Headphones'\n  Mixer name\t: 'Broadcom Mixer'\n"), false);
});

test('an HDMI default needs the panel', async () => {
    assert.equal(await needsPanel(null, "Card default 'vc4hdmi'/'vc4-hdmi'\n"), true);
});

test('an unreadable output needs the panel', async () => {
    assert.equal(await needsPanel(new Error('ENOENT'), ''), true);
    assert.equal(await needsPanel(null, 'something else'), true);
});
