// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
//
// v3 contract cases shared by the regular and guest camera pages. The page
// passes its context: `command(text)` drives the app's fixture (a console
// message in regular views, the title in guest views), and `nextFrame()`
// reads the number of the video element's next frame. The fixture checks
// its own side (requests, starts, endings, OnUnbound) on VERIFY.
import {startCameraPlayback} from './regular_camera_playback.mjs';

export const exactCamera = {video: {
  width: {exact: 160}, height: {exact: 96}, frameRate: {exact: 10},
}};

const check = (valid, detail) => { if (!valid) throw new Error(detail); };

export const nextEvent = (track, type) => new Promise(resolve => {
  track.addEventListener(type, resolve, {once: true});
});

// Opens the numbered camera and reads its frames 1-5 in order.
export async function firstFrames({media, video, nextFrame, command}, stream) {
  stream ??= await media.getUserMedia(exactCamera);
  const [track] = stream.getVideoTracks();
  const {deviceId, width, height, frameRate} = track.getSettings();
  check(deviceId && width === 160 && height === 96 && frameRate === 10,
        `Unexpected settings: ${JSON.stringify(track.getSettings())}`);
  video.srcObject = stream;
  const frames = [];
  let pending = startCameraPlayback(video, nextFrame, () => command('START_FRAMES'));
  while (frames.at(-1) !== 5) {
    const number = await pending;
    if (number !== 5) pending = nextFrame();
    if (number === frames.at(-1)) continue;
    check(number === frames.length + 1, `Out-of-order frame ${number} after ${frames}`);
    frames.push(number);
  }
  return {stream, track, frames};
}

// getUserMedia once the app's new binding has published its camera: until
// then the view has no camera (NotFoundError, or NotAllowedError). A waiting
// bound, not a speed check.
async function captureWhenBound(media) {
  for (let attempt = 0; attempt < 200; ++attempt) {
    try {
      return await media.getUserMedia(exactCamera);
    } catch (error) {
      check(['NotFoundError', 'NotAllowedError'].includes(error.name),
            `Unexpected rejection while rebinding: ${error.name}`);
      await new Promise(resolve => setTimeout(resolve, 50));
    }
  }
  throw new Error('The rebound camera never became available');
}

// Unbind mid-capture: the track ends (UNBOUND, then OnUnbound(UNBOUND), as
// the fixture checks); after its OnUnbound the app binds the view again
// (Clarification 8), and the page captures again.
async function unbind(context) {
  const {track, frames} = await firstFrames(context);
  const ended = nextEvent(track, 'ended');
  context.command('UNBIND');
  await ended;
  check(track.readyState === 'ended', 'Track live after Unbind');
  const again = await firstFrames(context, await captureWhenBound(context.media));
  again.track.stop();
  return {frames, rebound: again.frames};
}

// stream->End(): the track ends (REVOKED) and the grant is gone, so the next
// getUserMedia asks the app again.
async function appEnd(context) {
  const {track, frames} = await firstFrames(context);
  const ended = nextEvent(track, 'ended');
  context.command('END');
  await ended;
  const again = await context.media.getUserMedia(exactCamera);
  const [next] = again.getVideoTracks();
  check(next.readyState === 'live', 'No live track after asking again');
  next.stop();
  return {frames, asked_again: true};
}

// Grant reuse, then RevokeGrants: a second getUserMedia reuses the grant
// (no request; a second stream on the same device); revoking ends both
// tracks (REVOKED) and the next getUserMedia asks again.
async function revoke(context) {
  const {track, frames} = await firstFrames(context);
  const reused = await context.media.getUserMedia(exactCamera);
  const [second] = reused.getVideoTracks();
  check(second.readyState === 'live' && track.readyState === 'live',
        'Grant reuse did not give a second live track');
  const ended = Promise.all([nextEvent(track, 'ended'), nextEvent(second, 'ended')]);
  context.command('REVOKE');
  await ended;
  const again = await context.media.getUserMedia(exactCamera);
  const [next] = again.getVideoTracks();
  check(next.readyState === 'live', 'No live track after asking again');
  next.stop();
  return {frames, reused: true, asked_again: true};
}

export const contractCases = {'unbind': unbind, 'app-end': appEnd, 'revoke': revoke};
