// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_GUEST_CAPTURE_CLIENT_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_GUEST_CAPTURE_CLIENT_H_

#include <functional>
#include <memory>
#include <vector>

#include "base/containers/span.h"
#include "base/task/sequenced_task_runner.h"
#include "base/time/time.h"
#include "brave/alloy/guest/capture/audio_packetizer.h"
#include "brave/alloy/guest/capture/camera_broker.h"
#include "brave/alloy/guest/capture/display_broker.h"
#include "brave/alloy/guest/capture/camera_catalog.h"
#include "brave/alloy/guest/capture/microphone_broker.h"
#include "brave/alloy/guest/capture/playout_reference_front.h"
#include "brave/alloy/guest/capture/video_stream_front.h"
#include "brave/alloy/guest/session/extensions.h"

class AlloyGuestView;

namespace alloy::capture {

// Every capture kind of one guest view goes through one app-side binding:
// the view has one capture sink. Either provider may be absent.
struct GuestCaptureProviders {
  std::shared_ptr<MicrophoneProvider> microphone;
  std::vector<MicrophoneDevice> microphones;
  std::shared_ptr<CameraProvider> camera;
  std::vector<CameraCatalogEntry> cameras;
  std::shared_ptr<DisplayProvider> display;
  // On the binding's runner once the view ends (VIEW_CLOSED or
  // DISCONNECTED), before the endings and OnUnbound calls that ending causes.
  std::function<void(CaptureEndReason)> ended;
};

using GuestVideoPlane = VideoPlaneCopy;

// App-side video ingress for one binding, used on the binding's runner.
// Only stream IDs issued to this binding's camera or display provider
// address a feed; stream IDs never collide across kinds.
class GuestCaptureFeed {
 public:
  virtual ~GuestCaptureFeed() = default;
  virtual bool WriteFrame(uint64_t stream_id, VideoFrameFormat format,
                          base::span<const GuestVideoPlane> planes,
                          base::TimeTicks captured) = 0;
  virtual bool SetMuted(uint64_t stream_id, bool muted) = 0;
  // v3 section 2, row 4: the bound camera binding's whole catalog, sent in
  // order with the binding's other calls. False, with nothing sent, for an
  // invalid catalog or a binding without a camera provider.
  virtual bool SetCameraCatalog(std::vector<CameraCatalogEntry> catalog) = 0;
  // The same for the bound microphone binding (IsValidMicrophoneCatalog).
  virtual bool SetMicrophoneCatalog(std::vector<MicrophoneDevice> devices) = 0;
  // Every started stream: the app ends it (REVOKED; a microphone's or
  // camera's grant is revoked), or reports a late device failure
  // (DEVICE_ERROR).
  virtual bool EndStream(uint64_t stream_id) = 0;
  virtual bool FailStream(uint64_t stream_id) = 0;
  // Display audio: the app's interleaved float32 PCM at 48 kHz, stamped
  // with its capture time, re-chunked into the stream's ring (v3 section 4,
  // row 3). Until the guest has mapped the ring, writes find no free slots.
  virtual AudioWriteResult WriteAudio(uint64_t stream_id,
                                      const float* interleaved,
                                      size_t frames,
                                      base::TimeTicks first_sample,
                                      uint32_t frames_lost_before) = 0;
  // v3 section 2, row 2: the app's explicit, idempotent Unbind(). Every bound
  // kind unbinds in the guest: requests end CANCELLED/UNBOUND, streams
  // UNBOUND, grants drop, then each kind's provider gets OnUnbound. Nothing
  // more is sent for this binding afterwards.
  virtual void Unbind() = 0;
  // v3 section 2, row 5: revokes |document|'s grants for |kinds| (a mask of
  // kCaptureKind* bits), even while idle; affected streams end REVOKED.
  // False, with nothing sent, for an invalid document or mask, or after
  // Unbind().
  virtual bool RevokeGrants(uint64_t document, uint32_t kinds) = 0;
  // v3 section 5: the binding's playout reference, or null for none. Its
  // writes reach the guest's echo cancellation over one sealed ring for this
  // binding, sent once. Replacing or clearing it, the reference's release,
  // Unbind() and the view's end each detach that ring once; the guest then
  // has no reference. False, with nothing attached, after Unbind().
  virtual bool SetPlayoutReference(
      scoped_refptr<PlayoutReferenceFront> front) = 0;
};

using GuestCaptureReady =
    std::function<void(bool, std::shared_ptr<GuestCaptureFeed>)>;

// Internal bridge to the providers on the named app sequence. Only the exact
// ViewImpl's endpoint can attach the bridge. |ready| runs on |runner|.
bool BindGuestCapture(guest::ExtensionEndpoint endpoint,
                      scoped_refptr<base::SequencedTaskRunner> runner,
                      GuestCaptureProviders providers,
                      GuestCaptureReady ready);

// The public guest binder's entry (AlloyCaptureBindGuestView): |view| is the
// library's native view. False for a closed view, a session without the
// "capture" capability, or a view whose capture is already bound.
bool BindGuestViewCapture(AlloyGuestView* view,
                          scoped_refptr<base::SequencedTaskRunner> runner,
                          GuestCaptureProviders providers,
                          GuestCaptureReady ready);

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_GUEST_CAPTURE_CLIENT_H_
