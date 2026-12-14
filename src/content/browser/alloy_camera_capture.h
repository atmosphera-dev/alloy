// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CONTENT_BROWSER_ALLOY_CAMERA_CAPTURE_H_
#define CONTENT_BROWSER_ALLOY_CAMERA_CAPTURE_H_

#include <vector>

#include "base/functional/callback.h"
#include "base/memory/weak_ptr.h"
#include "base/time/time.h"
#include "brave/alloy/guest/capture/camera_broker.h"
#include "brave/alloy/guest/capture/camera_catalog.h"
#include "content/common/content_export.h"
#include "content/public/browser/global_routing_id.h"
#include "media/capture/video_capture_types.h"
#include "content/public/browser/weak_document_ptr.h"
#include "third_party/blink/public/common/mediastream/media_devices.h"
#include "third_party/blink/public/mojom/mediastream/media_devices.mojom-forward.h"

namespace base {
class SupportsUserData;
}
namespace gfx {
class ColorSpace;
}

namespace content {
class MediaDeviceSaltAndOrigin;
class RenderFrameHost;
class WebContents;
struct MediaStreamRequest;

// Internal binding for this exact view, never an outer view or its context.
CONTENT_EXPORT bool BindAlloyCamera(
    WebContents& view,
    std::shared_ptr<alloy::capture::CameraProvider> provider,
    std::vector<alloy::capture::CameraCatalogEntry> catalog);

// The camera half of the app's Unbind() (v3 section 2, row 2): pending
// camera requests end CANCELLED/UNBOUND, streams UNBOUND, grants drop, then
// the provider's OnUnbound. The view can be bound again. Idempotent.
CONTENT_EXPORT void UnbindAlloyCamera(WebContents& view);
// The camera half of RevokeGrants (v3 section 2, row 5): |document|'s camera
// grants drop, even while idle, and its camera streams end REVOKED.
CONTENT_EXPORT void RevokeAlloyCameraGrants(WebContents& view,
                                            uint64_t document);
CONTENT_EXPORT bool HasAlloyCameraGrantForDocument(WebContents& view,
                                                   uint64_t document);

CONTENT_EXPORT std::vector<blink::mojom::VideoInputDeviceCapabilitiesPtr>
BuildAlloyVideoInputCapabilities(
    const std::vector<alloy::capture::CameraCatalogEntry>& catalog,
    const MediaDeviceSaltAndOrigin& salt_and_origin);

// Regular-view ingress on UI. Only the stream ID issued by this view's
// binding can address a feed; neither catalog nor Chromium endpoint IDs can.
// The stream's front takes the same frames from any thread (gap 5).
using AlloyCameraPlane = alloy::capture::VideoPlaneCopy;

CONTENT_EXPORT bool WriteAlloyCameraFrame(
    WebContents& view,
    uint64_t stream_id,
    alloy::capture::VideoFrameFormat format,
    base::span<const AlloyCameraPlane> planes,
    base::TimeTicks captured,
    alloy::capture::VideoColorSpace color_space);
// Guest views: the camera provider is the guest-side host. Frames arrive as
// mapped app slots via DeliverAlloyCameraFrame; there is no browser copy pool.
CONTENT_EXPORT bool BindAlloyGuestCamera(
    WebContents& view,
    std::shared_ptr<alloy::capture::CameraProvider> provider,
    std::vector<alloy::capture::CameraCatalogEntry> catalog);
// |release| runs exactly once, when |bytes| are no longer read.
CONTENT_EXPORT bool DeliverAlloyCameraFrame(
    WebContents& view,
    uint64_t stream_id,
    alloy::capture::VideoFrameFormat format,
    base::span<const uint8_t> bytes,
    base::TimeTicks captured,
    const gfx::ColorSpace& color_space,
    base::OnceClosure release);
// Chromium starts or restarts the page's Alloy camera device in
// |requested| (on applyConstraints): a different device format ends the
// stream RECONFIGURE and starts a new one on the same device.
CONTENT_EXPORT void OnAlloyCameraDeviceStarting(
    GlobalRenderFrameHostId frame,
    const std::string& device_id,
    const media::VideoCaptureFormat& requested);
// v3 section 2, row 4: the bound camera binding's whole catalog. False, with
// nothing changed, for an invalid catalog or an unbound view. Devices that
// leave are withdrawn from pending requests; their streams end
// DEVICE_REMOVED and their grants drop.
CONTENT_EXPORT bool SetAlloyCameraCatalog(
    WebContents& view,
    std::vector<alloy::capture::CameraCatalogEntry> catalog);
CONTENT_EXPORT bool SetAlloyCameraMuted(WebContents& view,
                                       uint64_t stream_id,
                                       bool muted);
// The app's End() of a camera stream (REVOKED, its grant revoked) and a
// later Fail of a live one (DEVICE_ERROR, the grant stays); v3 section 4,
// rows 2 and 6. False for an unknown or ended stream.
CONTENT_EXPORT bool EndAlloyCameraStream(WebContents& view, uint64_t stream_id);
CONTENT_EXPORT bool FailAlloyCameraStream(WebContents& view,
                                         uint64_t stream_id);

// Construct on UI as the renderer's receiver binds, and resolve only on UI.
class CONTENT_EXPORT AlloyCameraAdmission {
 public:
  explicit AlloyCameraAdmission(RenderFrameHost& frame);
  ~AlloyCameraAdmission();

  RenderFrameHost* GetLiveFrame() const;
  uint64_t view_id() const { return view_id_; }
  std::vector<alloy::capture::CameraCatalogEntry> Catalog() const;
  blink::WebMediaDeviceInfoArray Enumerate() const;
  bool HasAnyGrant() const;
  bool HasDisplayVideoStream() const;
  // The request phase's camera candidates for Chromium's resolved selection:
  // each with its selected format and the device's advertised formats.
  std::vector<alloy::capture::CameraStreamInfo> StreamCandidates(
      base::span<const alloy::capture::CameraCandidate> selection) const;

 private:
  const WeakDocumentPtr document_;
  const base::WeakPtr<base::SupportsUserData> owner_;
  const uint64_t document_id_;
  const uint64_t view_id_;
};

}  // namespace content

#endif  // CONTENT_BROWSER_ALLOY_CAMERA_CAPTURE_H_
