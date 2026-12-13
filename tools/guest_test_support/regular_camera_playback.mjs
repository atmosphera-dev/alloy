// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later

export function startCameraPlayback(video, nextFrame, startFrames) {
  // Muted attribute autoplay can still be pending when the first capture
  // callback fires. Request playback before presenting the first frame, but
  // don't wait for play() to settle until the producer has been started.
  const playing = video.play();
  const frame = nextFrame();
  startFrames();
  return Promise.all([playing, frame]).then(([, number]) => number);
}
