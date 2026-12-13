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
#include "brave/alloy/guest/capture/camera_broker.h"
#include "brave/alloy/guest/capture/camera_catalog.h"
#include "brave/alloy/guest/capture/microphone_broker.h"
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
};

struct GuestCameraPlane {
  base::span<const uint8_t> bytes;
  size_t stride;
};

// App-side camera ingress for one binding, used on the binding's runner.
// Only stream IDs issued to this binding's camera provider address a feed.
class GuestCameraFeed {
 public:
  virtual ~GuestCameraFeed() = default;
  virtual bool WriteFrame(uint64_t stream_id, VideoFrameFormat format,
                          base::span<const GuestCameraPlane> planes,
                          base::TimeTicks captured) = 0;
  virtual bool SetMuted(uint64_t stream_id, bool muted) = 0;
};

using GuestCaptureReady =
    std::function<void(bool, std::shared_ptr<GuestCameraFeed>)>;

// Internal bridge to the providers on the named app sequence. Only the exact
// ViewImpl's endpoint can attach the bridge. |ready| runs on |runner|.
bool BindGuestCapture(guest::ExtensionEndpoint endpoint,
                      scoped_refptr<base::SequencedTaskRunner> runner,
                      GuestCaptureProviders providers,
                      GuestCaptureReady ready);

// Defined only in Verify; |view| is the native object unwrapped from OnReady.
bool BindGuestViewCaptureForTest(AlloyGuestView* view,
                                 scoped_refptr<base::SequencedTaskRunner> runner,
                                 GuestCaptureProviders providers,
                                 GuestCaptureReady ready);

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_GUEST_CAPTURE_CLIENT_H_
