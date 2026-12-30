<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Experimental capture API

`include/alloy/alloy_capture.h` lets the app supply a page's microphone,
camera and display capture. Alloy never opens a capture device itself, and
there is no fallback: the app owns the devices, the consent prompts and the
portals, and feeds Alloy the media. The API is experimental
(`CEF_API_ADDED(CEF_EXPERIMENTAL)`); see [Experimental SDK API](experimental-api.md)
for the API hash check.

The contract is the same for regular browsers and guest views. Only the
binder differs.

## API v1 migration

CEF's media permission hooks (`CefPermissionHandler::OnRequestMediaAccessPermission`
and `OnShowPermissionPrompt`) are never called for microphone, camera or
display capture in Alloy. `--enable-media-stream`, the default screen pick
and the loopback audio pick are disabled. Implement `AlloyCaptureProvider`
and bind it to the view instead. A view without a binding has no capture
devices: `getUserMedia` fails with `NotFoundError` or `NotAllowedError`.

## Binding and catalog

| # | Call | Contract |
|---|---|---|
| 1 | `AlloyCaptureBindBrowser(browser, provider)`, `AlloyCaptureBindGuestView(view, provider)` | Return the binding, or null when the view is invalid, already bound, or capture is unavailable (`AlloyGuestCapabilities::IsAvailable("capture")` for guest views). Popups and child browsers don't inherit a binding. The guest binder needs no `CefInitialize` |
| 2 | `binding->Unbind()` | Explicit and idempotent. Only `Unbind()` or the view closing unbinds; dropping references doesn't. A guest view may also refuse a bind after the binder returned: the binding then ends with `OnUnbound(DISCONNECTED)` and the view can be bound again |
| 3 | `AlloyCreateCaptureDevice(kind, id, label, group_id)`, `AddAudioFormat(48000, channels)`, `AddVideoFormat(width, height, fps, pixel_format)` | A device is immutable once passed to `SetDevices`. `id` is the app's stable ID and is never shown to the page: Chromium salts the page's `deviceId` and `groupId` |
| 4 | `binding->SetDevices(kind, devices)` | The whole list for that kind; the first is the default. False, with no change, for duplicate or empty IDs or unknown formats. Each call advances the catalog generation (`request->GetCatalogGeneration()`) and notifies the view's `devicechange` observers when the page-visible list changes. A device that disappears ends its streams `DEVICE_REMOVED` and drops its grants |
| 5 | `binding->RevokeGrants(document_id, kinds_mask)` | Revokes grants, even while idle. Affected streams end `REVOKED` |
| 6 | `AlloyCreatePlayoutReference(48000, channels)`, `binding->SetPlayoutReference(ref)` | Echo cancellation reference; see below |

**Enumeration and `devicechange`.** `navigator.mediaDevices.enumerateDevices()`
lists the bound view's microphone and camera catalogs (Chromium-salted
`deviceId` and `groupId`, first entry default) in both regular and guest views:

- while a document holds a live Alloy grant for that kind, it sees salted IDs
  and real labels;
- otherwise it sees one blank placeholder entry (`deviceId`, `label` and
  `groupId` empty) for each kind with devices, and zero entries when unbound or
  when that kind's catalog is empty;
- `SetDevices` fires `devicechange` on granted documents in that view when the
  page-visible list changes (device added, removed, reordered, or label/group
  changed), and does not fire on identical lists, camera format-only updates,
  or ungranted documents (including after `RevokeGrants` or navigation).
- Audio output enumeration is unchanged (regular views keep output-only
  discovery; guest views report the app output).

## Requests and grants

`provider->OnCaptureRequest(request)` describes the page's request: its
document ID, origins, main-frame flag, user gesture, kinds, the app device
IDs the page asked for (`GetRequestedDeviceIds`) and `IsExact()`, the catalog
generation, and the display options.

- **Answer once.** Build a selection with `AlloyCreateCaptureSelection()`
  (`SelectDevice`, `SelectDisplay`) and call `Allow(selection)`, or `Deny()`.
  An invalid selection returns false and doesn't consume the request. If the
  last app reference to an unanswered request is released, it's denied.
- **Device choice.** The app may pick any catalog device unless the request
  is exact. A request for a microphone and a camera has one `IsExact()`,
  true when either kind is exact; `Allow` then refuses a pick outside the
  requested devices only for the exact kind.
- **Kinds.** `getUserMedia` with a microphone and a camera must grant both,
  or `Deny()`. `getDisplayMedia` may grant video without audio.
- **Grants.** Microphone and camera grants belong to the document, the
  binding and the device. They outlive streams and end with the document,
  `RevokeGrants`, `stream->End()`, `Unbind` or device removal. While the
  document holds a grant for one kind, a request for both asks only about
  the other. Display capture never reuses consent. An active document grant
  (microphone for `AUDIO_CAPTURE`; camera or an active display video stream
  for `VIDEO_CAPTURE`) also satisfies `MediaPermission` for that exact
  document without writing to `ContentSettings`, so WebRTC ICE can gather
  local candidates while granted and returns to denied once revoked or ended.
- **Ending.** `OnCaptureRequestEnded(request_id, outcome, reason)` runs
  exactly once, also after `Allow` or `Deny`: `ADMITTED`, `DENIED`,
  `CANCELLED` (`DOCUMENT_ENDED`, `VIEW_CLOSED`, `UNBOUND` or `PAGE_ABORTED`)
  or `FAILED`. Close the app's prompt or portal session on `CANCELLED`.

## Streams

`OnAudioStreamStart(stream)` and `OnVideoStreamStart(stream)` start a stream
in the pending state. Use `stream->GetId()` as its only identity: two streams
on one device have their own IDs.

**Start.** Call exactly one of `Started` or `Fail`.

- `Started` returns false, and the start stays pending, for an out-of-range
  capacity or a format other than the requested one. Audio capacity is 8-64
  packets of 10 ms; video capacity is 2-8 frames.
- A camera stream must start in exactly its requested format, which is the
  advertised format Chromium selected for the page's constraints. If no
  advertised format satisfies them, `getUserMedia` fails with
  `OverconstrainedError` before the app is asked.
- A microphone stream must start with its requested channel count.
- Display audio has no requested channel count (`GetChannels()` returns 0);
  `Started` takes 1 or 2 channels.
- `Fail(reason)` maps to the page's error, and the stream ends `START_FAILED`:

| # | Reason | Page error |
|---|---|---|
| 1 | `BUSY` | `NotReadableError` |
| 2 | `NOT_FOUND` | `NotFoundError` |
| 3 | `NOT_ALLOWED` | `NotAllowedError` |
| 4 | `ERROR` | `AbortError` |

If any start of a multi-kind request (microphone and camera, or display
video and display audio) fails before the page has its streams, the page
gets that start's error and every stream of the request ends
`START_FAILED`. Once the page has its streams, each ends on its own. A
later `Fail` is a device error: the stream ends `DEVICE_ERROR` and the grant
stays.

**Formats.**

- Audio (microphone and display audio): 48000 Hz, 1 or 2 channels, float32
  little-endian, interleaved. Resample other rates in the app.
- Video: `ARGB8888` (memory order B, G, R, A; alpha ignored; upper-left
  origin), `NV12` (colour space per frame, BT.709 limited by default) or
  `YUY2`. Decode MJPEG in the app.
- Display frames may change size and format per frame. Camera frames must
  be the stream's format.

**Writing audio.** `Write(interleaved, frames, first_sample_time_us,
frames_lost_before)` takes up to 8192 frames, all or nothing, and Alloy
re-chunks them into 10 ms packets. The time is the acoustic capture time of
the first frame (the callback time minus the measured input delay).

| # | Result | Meaning |
|---|---|---|
| 1 | `ACCEPTED` | Queued |
| 2 | `FULL` | Dropped and counted as a gap; the stream continues. Also returned before the page can take audio |
| 3 | `INVALID` | Null data, zero or more than 8192 frames, a non-finite sample, or a time not after the previous write; counted, and the stream continues |
| 4 | `ENDED` | The stream has ended |

**Writing video.** `AcquireFrame(width, height, pixel_format)` returns a
frame, or null when every slot is busy (drop the frame; Alloy counts it) or
the stream has ended (`IsEnded()` tells which). Copy each plane with
`WritePlane`, set `SetCaptureTimeUs` and optionally `SetColorSpace`, then
`Submit()` once: `ACCEPTED`, `INVALID` (for example a second `Submit`) or
`ENDED`. Releasing an unsubmitted frame returns its slot; frames held after
the stream ends are safe to release. Chromium drops camera frames that
arrive faster than the stream's frame rate, so pace them at that rate.

**Producing.** `Write`, `WritePlane` and `Submit` never block.

**Controls.**

- `stream->End()`: the user or app stops the stream. It ends `REVOKED` and
  the document's grant for that device is revoked, so the page must ask
  again.
- `stream->SetMuted(bool)`: a hardware mute or privacy shutter. The page's
  `onmute` and `onunmute` fire at once, without a restart. Media submitted
  while muted is dropped and counted. No byte of a picture written while muted
  leaves the app. A frame that the app holds when the mute comes is wiped and
  dropped, also when the mute ends before its `Submit`. Chromium's no-frame heuristics don't
  override the app's mute.
- `OnRefreshRequested(stream_id)`: display only; the page needs a frame of
  a static source, so submit the current picture.
- `applyConstraints` that needs another camera format ends the stream
  `RECONFIGURE`, and a new stream starts without a new request. Display
  tracks never restart: Chromium adapts their frames.

**Ending.** `OnStreamEnded(stream_id, reason)` runs exactly once:

| # | Reason | When |
|---|---|---|
| 1 | `TRACK_STOPPED` | The page stopped a live track |
| 2 | `PAGE_ABORTED` | The page abandoned the stream before `Started` or `Fail` completed |
| 3 | `DOCUMENT_ENDED` | The document was replaced or destroyed, or its renderer went away |
| 4 | `REVOKED` | `RevokeGrants` or `stream->End()` |
| 5 | `DEVICE_REMOVED` | The device left the catalog |
| 6 | `UNBOUND` | `Unbind()` |
| 7 | `VIEW_CLOSED` | The view closed |
| 8 | `DISCONNECTED` | The guest connection was lost |
| 9 | `START_FAILED` | The start failed |
| 10 | `DEVICE_ERROR` | A `Fail` after the start, or a lost audio service |
| 11 | `RECONFIGURE` | Another camera format; a new stream follows |
| 12 | `PROTOCOL_FAULT` | The guest broke the ring protocol |

Display video and display audio are separate streams and end
independently. When the user stops sharing, end both.

## Threads and lifetime

- Every library method can be called from any thread.
- Provider callbacks run on one sequence per binding, and Alloy never
  re-enters them on the same stack. Library calls from inside a callback
  are allowed; their effects are queued.
- A producer thread may see `ENDED` before `OnStreamEnded` runs.
- Every request ends once, every stream ends once, and `OnUnbound(reason)`
  comes strictly after all of them. Alloy then releases the provider.
- All times are `CLOCK_MONOTONIC` microseconds, the same clock as
  `AlloyGuestMedia::GetAppTimeUs()`. Guest capture doesn't need
  `AlloyGuestMedia::Start`.

## Playout reference

The playout reference is for microphone echo cancellation, never for
display audio. Create one per output device (`AlloyCreatePlayoutReference`)
and share it across any number of regular and guest bindings with
`SetPlayoutReference`. `Write` and `Reset` are callable from any thread and
never block.

- **Format and writes.** `ref->Write(interleaved, frames, audible_time_us,
  flags)` takes 48000 Hz interleaved float32 (1 or 2 channels, up to 8192
  frames) and re-chunks it into 10 ms packets. Each write fans out to every
  attached binding (in guest views, over a sealed per-binding ring mapped
  read-only). A slow or full binding misses the write, records a gap, and
  gets a discontinuity before its next packets without blocking the writer or
  other bindings. The write result reflects only the reference's own front
  (`ACCEPTED`, `FULL` when no binding is attached, `INVALID` or `ENDED`).
- **Timing and pairing.** `audible_time_us` is the future `CLOCK_MONOTONIC`
  time the first frame will be heard (write time plus measured output delay),
  on the same clock as the microphone's `first_sample_time_us`. Alloy queues
  reference packets and releases each to the echo canceller just before the
  first capture block whose capture time is at or after `audible_time_us`,
  passing `delay = capture_time - audible_time` with no fixed delay constant.
  Write reference packets ahead of when they are heard; reference audio that
  arrives after its capture block has already passed is dropped and counted,
  never paired with a later block.
- **Discontinuities and reset.** `ALLOY_PLAYOUT_FLAG_DISCONTINUITY` (and
  fan-out gaps) travel in order with the packets and clear the echo
  canceller's playout FIFO; queued reference packets heard at or after the
  new timeline are superseded. Call `ref->Reset()` when the output device
  changes: it drops partial and queued packets, starts a new timeline, and
  re-initializes APM so no stale delay estimate carries over.
- **Lifetime.** `SetPlayoutReference(null)`, replacing the reference,
  releasing the reference, `Unbind`, view close and guest disconnect each
  detach that binding's reference exactly once, with no reference writes
  reaching a retired binding.
- **Regular views.** Page audio that plays natively keeps Chromium's own
  echo reference while no app reference is set. Setting one switches echo
  cancellation to it, for apps that play page audio themselves; clearing it
  switches back.
- **Guest views.** Page audio always goes through the app, so echo
  cancellation needs the app's reference. Without it (or after detaching),
  there is no echo reference.
