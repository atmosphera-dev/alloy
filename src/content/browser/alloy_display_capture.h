// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CONTENT_BROWSER_ALLOY_DISPLAY_CAPTURE_H_
#define CONTENT_BROWSER_ALLOY_DISPLAY_CAPTURE_H_

#include <memory>
#include <string>
#include <string_view>

#include "base/memory/weak_ptr.h"
#include "base/time/time.h"
#include "base/unguessable_token.h"
#include "brave/alloy/guest/capture/display_broker.h"
#include "content/browser/alloy_camera_capture.h"
#include "content/common/content_export.h"
#include "content/public/browser/weak_document_ptr.h"
#include "media/mojo/mojom/display_media_information.mojom.h"
#include "third_party/blink/public/mojom/mediastream/media_stream.mojom-forward.h"

namespace base {
class SupportsUserData;
}
namespace gfx {
class ColorSpace;
}
namespace media {
class VideoCaptureDevice;
}

namespace content {
class RenderFrameHost;
class WebContents;
struct MediaStreamRequest;

// The renderer-visible device ID of every Alloy display track. It names no
// source; the session ID identifies the track.
inline constexpr char kAlloyDisplayDeviceId[] = "alloy-display";
inline constexpr char kAlloyDisplayAudioDeviceId[] = "alloy-display-audio";

// The browser-private, one-shot launch ID. It is never a desktop media ID.
inline constexpr char kAlloyDisplayEndpointPrefix[] = "alloy-display-endpoint-";
bool IsAlloyDisplayEndpoint(std::string_view id);
std::string AlloyDisplayEndpointId(base::UnguessableToken endpoint);
// Whether |type| is a getDisplayMedia video stream routed through Alloy's
// display provider (including preferCurrentTab: true).
bool IsAlloyDisplayVideoType(blink::mojom::MediaStreamType type);

// The page error for a failed start (v3 section 4, row 2).
blink::mojom::MediaStreamRequestResult AlloyStartFailureResult(
    alloy::capture::CaptureStartFailure failure);
media::mojom::DisplayMediaInformationPtr AlloyDisplayMediaInformation(
    const alloy::capture::DisplaySource& source);

// Internal binding for this exact view, never an outer view or its context.
CONTENT_EXPORT bool BindAlloyDisplay(
    WebContents& view,
    std::shared_ptr<alloy::capture::DisplayProvider> provider);

// The display half of the app's Unbind() (v3 section 2, row 2): pending
// requests end CANCELLED/UNBOUND, streams UNBOUND, then the provider's
// OnUnbound. The view can be bound again. Idempotent.
CONTENT_EXPORT void UnbindAlloyDisplay(WebContents& view);
// The display half of RevokeGrants (v3 section 2, row 5): |document|'s
// display streams of the |kinds| mask's display kinds end REVOKED.
CONTENT_EXPORT void RevokeAlloyDisplayCapture(WebContents& view,
                                              uint64_t document,
                                              uint32_t kinds);
CONTENT_EXPORT bool HasAlloyDisplayVideoStreamForDocument(WebContents& view,
                                                          uint64_t document);

// Regular-view ingress on UI, addressed only by this binding's stream IDs.
// Every frame may have its own size and pixel format.
CONTENT_EXPORT bool WriteAlloyDisplayFrame(
    WebContents& view,
    uint64_t stream_id,
    alloy::capture::VideoFrameFormat format,
    base::span<const AlloyCameraPlane> planes,
    base::TimeTicks captured,
    alloy::capture::VideoColorSpace color_space);
// Guest views: the display provider is the guest-side host. Frames arrive
// as mapped app slots; there is no browser copy pool. |release| runs exactly
// once, when |bytes| are no longer read.
CONTENT_EXPORT bool BindAlloyGuestDisplay(
    WebContents& view,
    std::shared_ptr<alloy::capture::DisplayProvider> provider);
CONTENT_EXPORT bool DeliverAlloyDisplayFrame(
    WebContents& view,
    uint64_t stream_id,
    alloy::capture::VideoFrameFormat format,
    base::span<const uint8_t> bytes,
    base::TimeTicks captured,
    const gfx::ColorSpace& color_space,
    base::OnceClosure release);
// A guest view's display audio packet, read from the app's ring. False
// while the page isn't recording it or for any other stream.
CONTENT_EXPORT bool PushAlloyDisplayAudio(WebContents& view,
                                          uint64_t stream_id,
                                          alloy::capture::MicrophonePacket packet);
// A regular view's app PCM for a display audio stream: interleaved float32
// at 48 kHz, up to 8192 frames (v3 section 4, row 3).
CONTENT_EXPORT alloy::capture::AudioWriteResult WriteAlloyDisplayAudio(
    WebContents& view,
    uint64_t stream_id,
    const float* interleaved,
    size_t frames,
    base::TimeTicks first_sample,
    uint32_t frames_lost_before);
CONTENT_EXPORT bool SetAlloyDisplayMuted(WebContents& view,
                                         uint64_t stream_id,
                                         bool muted);
// The app ends the stream (REVOKED) or reports a late device failure.
CONTENT_EXPORT bool EndAlloyDisplayStream(WebContents& view,
                                          uint64_t stream_id);
CONTENT_EXPORT bool FailAlloyDisplayStream(WebContents& view,
                                           uint64_t stream_id);
// Guest views: the app's ring broke its contract (PROTOCOL_FAULT).
CONTENT_EXPORT bool AlloyDisplayProtocolFault(WebContents& view,
                                              uint64_t stream_id);

// IO thread, in-process launcher only. Consumes the endpoint's single launch;
// returns null for an unknown, ended or already launched endpoint.
std::unique_ptr<media::VideoCaptureDevice> TakeAlloyDisplayDevice(
    const std::string& device_id);

// Construct on UI as the renderer's receiver binds, and resolve only on UI.
class CONTENT_EXPORT AlloyDisplayAdmission {
 public:
  explicit AlloyDisplayAdmission(RenderFrameHost& frame);
  ~AlloyDisplayAdmission();

  RenderFrameHost* GetLiveFrame() const;
  alloy::capture::CaptureRelease Request(
      const MediaStreamRequest& request,
      alloy::capture::DisplayBroker::RequestReady ready) const;
  // The page release of an admitted display audio stream of this view.
  alloy::capture::CaptureRelease ReleaseFor(
      alloy::capture::DisplayBroker::Endpoint endpoint) const;

 private:
  const WeakDocumentPtr document_;
  const base::WeakPtr<base::SupportsUserData> owner_;
  const uint64_t document_id_;
};

}  // namespace content

#endif  // CONTENT_BROWSER_ALLOY_DISPLAY_CAPTURE_H_
