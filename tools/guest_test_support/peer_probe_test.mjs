// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later

import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {test} from 'node:test';

const page = readFileSync(new URL('peer_probe.html', import.meta.url), 'utf8');
const detection = page.slice(page.indexOf('function goertzel('),
                             page.indexOf('// Reject |promise| with a stage-specific error'));
const detectTones = new Function(`${detection}; return detectTones;`)();
const RATE = 48000;

// The tones the far side names in a recording of [tone or 0 for silence, ms].
// Tone 11 is 1500 Hz, which is none of the eight.
function heard(...parts) {
  const pcm = Float32Array.from(parts.flatMap(([tone, ms]) =>
    Array.from({length: ms * RATE / 1000}, (_, i) =>
      tone && 0.25 * Math.sin(2 * Math.PI * (400 + 100 * tone) * i / RATE))));
  const chunks = [{start: 0, len: pcm.length, recv_us: pcm.length * 1e6 / RATE}];
  return detectTones(pcm, chunks, RATE).map(({tone}) => tone);
}

test('names every whole tone', () => {
  assert.deepEqual(heard([0, 40], [1, 360], [0, 40], [2, 360], [0, 40], [3, 360], [0, 40]), [1, 2, 3]);
});

test('names the end of a tone by itself and not by the tone after it', () => {
  for (const ms of [12, 20, 42, 52, 62, 100, 200]) {
    assert.deepEqual(heard([0, 40], [1, ms], [0, 40], [2, 360], [0, 40], [3, 360], [0, 40]), [1, 2, 3], `${ms} ms`);
  }
});

test('hears a tone with a break in it twice', () => {
  for (const ms of [12, 20, 50, 90, 180, 300]) {
    assert.deepEqual(heard([0, 40], [2, ms], [0, 40], [2, 320 - ms], [0, 40], [3, 360], [0, 40]), [2, 2, 3], `${ms} ms`);
  }
});

test('does not take a short other sound for a tone', () => {
  for (const ms of [12, 50, 200]) {
    assert.deepEqual(heard([0, 40], [7, 360], [0, 40], [11, ms], [0, 40], [1, 360], [0, 40]), [7, 0, 1], `${ms} ms`);
  }
});
