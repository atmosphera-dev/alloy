// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later

import assert from 'node:assert/strict';
import {test} from 'node:test';
import {startCameraPlayback} from './regular_camera_playback.mjs';

test('starts playback and arms the canvas before asking for the first frame', async () => {
  let startPlaying;
  let painting;
  const video = {
    play() {
      // A real video can wait until the first frame before resolving play().
      return new Promise(resolve => { startPlaying = resolve; });
    },
  };
  const number = await startCameraPlayback(video,
    () => new Promise(resolve => { painting = resolve; }),
    () => {
      assert.equal(typeof startPlaying, 'function', 'Playback was not requested');
      assert.equal(typeof painting, 'function', 'First frame observer was not armed');
      startPlaying();
      painting(1);
    });
  assert.equal(number, 1);
});

test('reports a playback error even when the first frame never paints', async () => {
  const reason = new Error('Playback denied');
  const frame = startCameraPlayback({play: () => Promise.reject(reason)},
    () => new Promise(() => {}), () => {});
  const outcome = await Promise.race([
    frame.catch(error => error),
    new Promise(resolve => setImmediate(() => resolve('Playback failure was not observed'))),
  ]);
  assert.equal(outcome, reason);
});
