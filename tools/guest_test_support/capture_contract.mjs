// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
//
// v3 contract cases shared by the regular and guest camera pages. The page
// passes its context: `command(text)` drives the app's fixture (a console
// message in regular views, the title in guest views), `nextFrame()` reads
// the number of the video element's next frame, and the optional
// `settled()` waits until the app has seen every stream of the case end
// (regular views, which close at the page's result), and `restarted()`
// until the app has a camera's restarted stream. The fixture checks its own
// side (requests, starts, endings, OnUnbound) on VERIFY.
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
  // Only the video: a combined stream's microphone isn't played out.
  video.srcObject = new MediaStream([track]);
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

// The microphone without processing, so the page reads the fixture's tones.
export const microphone = {audio: {
  echoCancellation: false, noiseSuppression: false, autoGainControl: false,
}};

// Opens the microphone and reads its audio: ten chunks that carry the
// fixture's tone (peak 0.25). A clone feeds the reader, so the page's own
// track stays live.
export async function firstAudio({media}, stream) {
  stream ??= await media.getUserMedia(microphone);
  const [track] = stream.getAudioTracks();
  const clone = track.clone();
  const reader = new MediaStreamTrackProcessor({track: clone}).readable.getReader();
  let chunks = 0;
  while (chunks < 10) {
    const {value, done} = await reader.read();
    check(!done, 'The microphone track ended while it was read');
    const pcm = new Float32Array(value.numberOfFrames);
    value.copyTo(pcm, {planeIndex: 0, format: 'f32-planar'});
    value.close();
    if (pcm.some(sample => Math.abs(sample) > 0.1)) ++chunks;
  }
  await reader.cancel();
  clone.stop();
  check(track.readyState === 'live', 'The microphone track ended after reading');
  return {stream, track, frames: chunks};
}

// What a contract case captures: the camera (frames 1-5) or the microphone
// (tone chunks).
const kinds = {
  camera: {constraints: exactCamera, first: firstFrames, tracks: s => s.getVideoTracks()},
  microphone: {constraints: microphone, first: firstAudio, tracks: s => s.getAudioTracks()},
};

// getUserMedia once the app's new binding has published its device: until
// then the view has none (NotFoundError, or NotAllowedError). A waiting
// bound, not a speed check.
async function captureWhenBound(media, constraints) {
  for (let attempt = 0; attempt < 200; ++attempt) {
    try {
      return await media.getUserMedia(constraints);
    } catch (error) {
      check(['NotFoundError', 'NotAllowedError'].includes(error.name),
            `Unexpected rejection while rebinding: ${error.name}`);
      await new Promise(resolve => setTimeout(resolve, 50));
    }
  }
  throw new Error('The rebound device never became available');
}

// The page's next getUserMedia after the grant went: the app is asked again
// (the fixture counts the requests) and the new track is live.
async function askAgain(kind, context) {
  const [next] = kind.tracks(await context.media.getUserMedia(kind.constraints));
  check(next.readyState === 'live', 'No live track after asking again');
  next.stop();
  await context.settled?.();
}

// Unbind mid-capture: the track ends (UNBOUND, then OnUnbound(UNBOUND), as
// the fixture checks); after its OnUnbound the app binds the view again
// (Clarification 8), and the page captures again.
const unbind = kind => async context => {
  const {track, frames} = await kind.first(context);
  const ended = nextEvent(track, 'ended');
  context.command('UNBIND');
  await ended;
  check(track.readyState === 'ended', 'Track live after Unbind');
  const again = await kind.first(
      context, await captureWhenBound(context.media, kind.constraints));
  again.track.stop();
  await context.settled?.();
  return {frames, rebound: again.frames};
};

// stream->End(): the track ends (REVOKED) and the grant is gone, so the next
// getUserMedia asks the app again.
const appEnd = kind => async context => {
  const {track, frames} = await kind.first(context);
  const ended = nextEvent(track, 'ended');
  context.command('END');
  await ended;
  await askAgain(kind, context);
  return {frames, asked_again: true};
};

// Grant reuse, then RevokeGrants: a second getUserMedia reuses the grant
// (no request; a second stream on the same device); revoking ends both
// tracks (REVOKED) and the next getUserMedia asks again.
const revoke = kind => async context => {
  const {track, frames} = await kind.first(context);
  const [second] = kind.tracks(await context.media.getUserMedia(kind.constraints));
  check(second.readyState === 'live' && track.readyState === 'live',
        'Grant reuse did not give a second live track');
  const ended = Promise.all([nextEvent(track, 'ended'), nextEvent(second, 'ended')]);
  context.command('REVOKE');
  await ended;
  await askAgain(kind, context);
  return {frames, reused: true, asked_again: true};
};

// The page's rejection name for a capture that must fail.
async function rejection(operation) {
  try {
    (await operation()).getTracks().forEach(track => track.stop());
  } catch (error) {
    return error.name;
  }
  throw new Error('Capture unexpectedly succeeded');
}

// A Fail(reason) in the app's start reaches the page as its error (v3
// section 4, row 2).
const startErrors = {
  'start-busy': 'NotReadableError', 'start-not-found': 'NotFoundError',
  'start-not-allowed': 'NotAllowedError', 'start-error': 'AbortError',
};
const startFailure = (kind, reason) => async context => {
  const name = await rejection(() => context.media.getUserMedia(kind.constraints));
  check(name === startErrors[reason], `Expected ${startErrors[reason]}, got ${name}`);
  await context.settled?.();
  return {rejection: name};
};

// The page captures once and stops: after the app's refused Started calls
// (Clarifications 1 and 4) or its refused writes (v3 section 4, rows 3-5),
// the stream still delivers.
const captureOnce = kind => async context => {
  const {track, frames} = await kind.first(context);
  track.stop();
  await context.settled?.();
  return {frames};
};

// The app's device goes away (v3 section 2, row 4): the track ends
// (DEVICE_REMOVED) and the device is gone; once the app publishes it again
// the grant is gone too, so the page's getUserMedia asks again.
const removal = kind => async context => {
  const {track, frames} = await kind.first(context);
  const ended = nextEvent(track, 'ended');
  context.command('REMOVE');
  await ended;
  const gone = await rejection(() => context.media.getUserMedia(kind.constraints));
  check(gone === 'NotFoundError', `Expected NotFoundError, got ${gone}`);
  context.command('RESTORE');
  const [next] = kind.tracks(await captureWhenBound(context.media, kind.constraints));
  check(next.readyState === 'live', 'No live track after the device came back');
  next.stop();
  await context.settled?.();
  return {frames, removed: gone};
};

// Clarification 3 for the microphone: the app's mute and unmute reach the
// page at once, in order, and the same stream delivers again afterwards
// (no restart). Decision (f): the microphone reports its one channel.
async function microphoneMute(context) {
  const {stream, track} = await firstAudio(context);
  check(track.getSettings().channelCount === 1,
        `Unexpected channels: ${JSON.stringify(track.getSettings())}`);
  const events = [];
  track.addEventListener('mute', () => events.push('mute'));
  track.addEventListener('unmute', () => events.push('unmute'));
  const muted = nextEvent(track, 'mute');
  context.command('MUTE');
  await muted;
  check(track.muted, 'Track not muted');
  const unmuted = nextEvent(track, 'unmute');
  context.command('UNMUTE');
  await unmuted;
  check(!track.muted && events.join() === 'mute,unmute', `Events: ${events}`);
  const again = await firstAudio(context, stream);
  track.stop();
  await context.settled?.();
  return {events, frames: again.frames};
}

// Decision (f): in a request that isn't exact the app may pick another
// catalog camera; the page's track is that camera and delivers.
async function pickOther(context) {
  const {track, frames} = await firstFrames(context);
  check(track.label === 'Alloy numbered camera 2', `Unexpected camera: ${track.label}`);
  track.stop();
  await context.settled?.();
  return {frames, label: track.label};
}

// The camera's other format (the fixture's second).
const largeCamera = {width: {exact: 320}, height: {exact: 192}, frameRate: {exact: 10}};

// v3 section 4, row 9: applyConstraints needs the camera's other format, so
// the stream ends RECONFIGURE and a new one starts without asking; the
// track keeps going at the new size.
async function reconfigure(context) {
  const {track, frames} = await firstFrames(context);
  await track.applyConstraints(largeCamera);
  const {width, height} = track.getSettings();
  check(width === 320 && height === 192, `Unexpected size: ${width}x${height}`);
  // The new stream's first frame is the fixture's frame 6.
  let number = 0;
  const pending = context.nextFrame();
  context.command('RESUME_FRAMES');
  for (let attempt = 0; attempt < 20 && number !== 6; ++attempt) {
    number = await (attempt ? context.nextFrame() : pending);
  }
  check(number === 6, `No frame 6 from the new stream (${number})`);
  track.stop();
  await context.settled?.();
  return {frames, after: number, width, height};
}

// Clarification 2: the page stops the track while the restarted stream's
// start is still pending: that stream ends PAGE_ABORTED.
async function reconfigureAbort(context) {
  const {track, frames} = await firstFrames(context);
  // Its outcome doesn't matter: the track is stopped before it settles.
  track.applyConstraints(largeCamera).catch(() => {});
  await context.restarted();
  track.stop();
  await context.settled?.();
  return {frames};
}

// The microphone and the numbered camera in one request.
const both = {...microphone, video: exactCamera.video};

// One request for both kinds: the app is asked once and both tracks carry
// the fixture's media (Note (4)).
async function combined(context) {
  const stream = await context.media.getUserMedia(both);
  const {frames} = await firstFrames(context, stream);
  const {frames: chunks} = await firstAudio(context, stream);
  stream.getTracks().forEach(track => track.stop());
  await context.settled?.();
  return {frames, chunks};
}

// The document holds the camera's grant (it outlives the stopped stream):
// the combined request asks the app about the microphone only (Note (4)).
async function combinedReuse(context) {
  const first = await firstFrames(context);
  first.track.stop();
  const stream = await context.media.getUserMedia(both);
  const {frames: chunks} = await firstAudio(context, stream);
  check(stream.getVideoTracks()[0].readyState === 'live', 'No live camera track');
  stream.getTracks().forEach(track => track.stop());
  await context.settled?.();
  return {frames: first.frames, chunks};
}

// Clarification 7: with the grants revoked, an exact microphone and an open
// camera in one request; the app gets the exact microphone.
async function combinedExact(context) {
  const stream = await context.media.getUserMedia(both);
  const [mic] = stream.getAudioTracks();
  const [camera] = stream.getVideoTracks();
  const {deviceId} = mic.getSettings();
  const ended = Promise.all([nextEvent(mic, 'ended'), nextEvent(camera, 'ended')]);
  context.command('REVOKE_ALL');
  await ended;
  const again = await context.media.getUserMedia(
      {audio: {...microphone.audio, deviceId: {exact: deviceId}}, video: exactCamera.video});
  const exact = again.getAudioTracks()[0].getSettings().deviceId === deviceId;
  again.getTracks().forEach(track => track.stop());
  check(exact, 'The exact microphone was not the one granted');
  await context.settled?.();
  return {exact};
}

// Clarification 6: the camera's start fails, so the whole request fails
// with its error.
async function combinedStartFail(context) {
  const name = await rejection(() => context.media.getUserMedia(both));
  check(name === 'NotReadableError', `Expected NotReadableError, got ${name}`);
  await context.settled?.();
  return {rejection: name};
}

export const contractCases = {
  'unbind': unbind(kinds.camera),
  'app-end': appEnd(kinds.camera),
  'revoke': revoke(kinds.camera),
  'mic-unbind': unbind(kinds.microphone),
  'mic-app-end': appEnd(kinds.microphone),
  'mic-revoke': revoke(kinds.microphone),
  'started-retry': captureOnce(kinds.camera),
  'mic-started-retry': captureOnce(kinds.microphone),
  'writes': captureOnce(kinds.camera),
  'mic-writes': captureOnce(kinds.microphone),
  'removal': removal(kinds.camera),
  'mic-mute': microphoneMute,
  'pick-other': pickOther,
  'reconfigure': reconfigure,
  'reconfigure-abort': reconfigureAbort,
  'mic-removal': removal(kinds.microphone),
  'combined': combined,
  'combined-reuse': combinedReuse,
  'combined-exact': combinedExact,
  'combined-start-fail': combinedStartFail,
};
for (const reason of Object.keys(startErrors)) {
  contractCases[reason] = startFailure(kinds.camera, reason);
  contractCases['mic-' + reason] = startFailure(kinds.microphone, reason);
}
