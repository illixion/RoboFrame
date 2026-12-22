'use strict';

// Where sound comes out decides whether a playAudio needs the panel. HDMI
// audio is silent with the output switched off; an analog jack, USB or I2S
// device plays either way.

const { execFile } = require('child_process');

// 'amixer info' names the card behind ALSA's default, e.g.
// "Card default 'vc4hdmi'/'vc4-hdmi'". Anything that can't be read (no
// amixer, no default device, not Linux) counts as needing the panel.
function audioNeedsPanel(callback, run = execFile) {
  run('amixer', ['info'], { timeout: 3000 }, (error, stdout) => {
    const card = !error && /^Card default (.*)$/m.exec(String(stdout));
    callback(!card || /hdmi/i.test(card[1]));
  });
}

module.exports = { audioNeedsPanel };
