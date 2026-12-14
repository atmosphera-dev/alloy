// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CONTENT_BROWSER_ALLOY_MICROPHONE_CAPTURE_H_
#define CONTENT_BROWSER_ALLOY_MICROPHONE_CAPTURE_H_

#include <string>
#include <vector>

#include "base/memory/weak_ptr.h"
#include "brave/alloy/guest/capture/device_requests.h"
#include "brave/alloy/guest/capture/microphone_broker.h"
#include "content/common/content_export.h"
#include "content/public/browser/weak_document_ptr.h"
#include "third_party/blink/public/common/mediastream/media_devices.h"
#include "third_party/blink/public/common/permissions/permission_utils.h"
#include "third_party/blink/public/mojom/mediastream/media_devices.mojom-forward.h"

namespace content {
class AlloyCaptureDocument;
class MediaDeviceSaltAndOrigin;
class RenderFrameHost;
class WebContents;
struct MediaStreamRequest;

CONTENT_EXPORT std::shared_ptr<alloy::capture::CaptureViewOwner>
GetOrCreateAlloyCaptureViewOwner(WebContents& view);
CONTENT_EXPORT alloy::capture::CaptureViewOwner::Document
GetOrCreateAlloyCaptureDocumentID(RenderFrameHost& frame);
CONTENT_EXPORT alloy::capture::CaptureViewOwner::Document
GetAlloyCaptureDocumentID(RenderFrameHost& frame);

// Decision 2026-12-13 (g): true when |frame|'s exact document holds an active
// Alloy capture grant satisfying |permission| (microphone for AUDIO_CAPTURE;
// camera or an active live display video stream for VIDEO_CAPTURE). Never
// creates a document ID or writes ContentSettings.
CONTENT_EXPORT bool HasAlloyCaptureGrantForDocument(
    RenderFrameHost& frame,
    blink::PermissionType permission);

// Clarification 9: notifies MediaDevicesManager on IO when a view's
// microphone or camera catalog visibly changes.
CONTENT_EXPORT void NotifyAlloyMediaDevicesChanged(
    uint64_t view_id,
    blink::mojom::MediaDeviceType type,
    blink::WebMediaDeviceInfoArray devices);

CONTENT_EXPORT std::vector<blink::mojom::AudioInputDeviceCapabilitiesPtr>
BuildAlloyAudioInputCapabilities(
    const std::vector<alloy::capture::MicrophoneBroker::Entry>& catalog,
    const MediaDeviceSaltAndOrigin& salt_and_origin);

// Internal to the browser process. The embedder adapter installs the binding
// in the exact WebContents, never in its context, process, or outer view.
CONTENT_EXPORT scoped_refptr<alloy::capture::MicrophoneBroker>
GetOrCreateAlloyMicrophoneBroker(WebContents& view);

// The view's microphone and camera request phase.
CONTENT_EXPORT alloy::capture::DeviceRequests* GetOrCreateAlloyDeviceRequests(
    WebContents& view);

// The page's microphone and/or camera request from |frame|'s live document
// (v3 section 3). |requested| holds the page's deviceId constraint as catalog
// IDs (decision (f)). |ready| reports the published streams or the page's
// error.
CONTENT_EXPORT alloy::capture::DeviceRequests::Releases RequestAlloyDevices(
    RenderFrameHost& frame,
    const MediaStreamRequest& request,
    alloy::capture::DeviceRequests::Candidates candidates,
    alloy::capture::RequestedDevices requested,
    alloy::capture::DeviceRequests::Ready ready);

// v3 section 2, row 2: the app's Unbind() of the view's capture binding,
// every kind in turn (microphone |binding|, camera, display). Each kind ends
// its pending requests CANCELLED/UNBOUND and its streams UNBOUND, drops its
// grants and then calls its provider's OnUnbound. Idempotent; the view can
// be bound again.
CONTENT_EXPORT void UnbindAlloyCapture(
    WebContents& view,
    alloy::capture::MicrophoneBroker::Binding binding);

// v3 section 2, row 5: revokes |document|'s grants for each kind in |kinds|
// (kCaptureKind* bits), even while idle; affected streams end REVOKED.
// False, with nothing changed, for an invalid mask.
CONTENT_EXPORT bool RevokeAlloyCaptureGrants(
    WebContents& view,
    alloy::capture::MicrophoneBroker::Binding binding,
    uint64_t document,
    uint32_t kinds);

// The native guest view installs its shared referee before admitting a page.
CONTENT_EXPORT scoped_refptr<alloy::capture::MicrophoneBroker>
InstallAlloyGuestMicrophoneBroker(
    WebContents& view, uint64_t view_id,
    std::shared_ptr<alloy::guest::ViewReferee> referee);

// Regular-view ingress on UI, addressed only by this view's stream IDs: the
// app's interleaved float32 PCM at 48 kHz, up to 8192 frames (v3 section 4,
// row 3), the app's End() (REVOKED) and a late device failure.
CONTENT_EXPORT alloy::capture::AudioWriteResult WriteAlloyMicrophoneAudio(
    WebContents& view,
    uint64_t stream_id,
    const float* interleaved,
    size_t frames,
    base::TimeTicks first_sample,
    uint32_t frames_lost_before);
CONTENT_EXPORT bool EndAlloyMicrophoneStream(WebContents& view,
                                             uint64_t stream_id);
CONTENT_EXPORT bool FailAlloyMicrophoneStream(WebContents& view,
                                              uint64_t stream_id);
// The app's mute (clarification 3): the page's track mutes at once.
CONTENT_EXPORT bool SetAlloyMicrophoneMuted(WebContents& view,
                                            uint64_t stream_id,
                                            bool muted);

// Capture synchronously on UI at Mojo receiver binding. Copies can pass
// through IO, but only UI may resolve them. A stale copy cannot reacquire
// authority even if the same RFH is reused or restored.
class CONTENT_EXPORT AlloyMicrophoneAdmission {
 public:
  explicit AlloyMicrophoneAdmission(RenderFrameHost& frame);
  AlloyMicrophoneAdmission(const AlloyMicrophoneAdmission&);
  AlloyMicrophoneAdmission& operator=(const AlloyMicrophoneAdmission&);
  ~AlloyMicrophoneAdmission();

  RenderFrameHost* GetLiveFrame() const;
  uint64_t view_id() const { return view_id_; }
  std::vector<alloy::capture::MicrophoneBroker::Entry> Catalog() const;
  blink::WebMediaDeviceInfoArray Enumerate() const;
  bool HasConsent(const std::string& id) const;
  bool HasAnyGrant() const;

 private:
  WeakDocumentPtr document_;
  base::WeakPtr<AlloyCaptureDocument> admission_;
  uint64_t view_id_ = 0;
};

}  // namespace content

#endif  // CONTENT_BROWSER_ALLOY_MICROPHONE_CAPTURE_H_
