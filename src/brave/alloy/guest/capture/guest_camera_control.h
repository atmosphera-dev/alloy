// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_GUEST_CAMERA_CONTROL_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_GUEST_CAMERA_CONTROL_H_

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "brave/alloy/guest/capture/camera_broker.h"
#include "brave/alloy/guest/capture/camera_catalog.h"
#include "brave/alloy/guest/capture/guest_capture_control.h"

namespace alloy::capture {

// App -> guest calls.
inline constexpr auto& kCameraCatalog = guest::kCameraCatalogOperation;
inline constexpr char kCameraStarted[] = "camera-started";
inline constexpr char kCameraFail[] = "camera-fail";
inline constexpr char kCameraMute[] = "camera-mute";
// The app's End() and a later Fail of a started stream (owner-only payload,
// PackDisplayOwner), as the microphone's and the display's.
inline constexpr char kCameraStop[] = "camera-stop";
inline constexpr char kCameraDeviceError[] = "camera-device-error";
// Frames use guest::kCameraFrameOperation, paired with one sealed slot FD.
// Guest -> app events.
inline constexpr char kCameraStart[] = "camera-start";
inline constexpr char kCameraEnd[] = "camera-end";
inline constexpr char kCameraUnbound[] = "camera-unbound";

// kCaptureRevoke: a document ID and a valid kinds mask (IsValidCaptureKinds).
struct CaptureRevoke {
  uint64_t document = 0;
  uint32_t kinds = 0;
  friend bool operator==(const CaptureRevoke&, const CaptureRevoke&) = default;
};
bool PackCaptureRevoke(const CaptureRevoke& revoke, std::string* payload);
std::optional<CaptureRevoke> UnpackCaptureRevoke(const std::string& payload);

bool PackCameraCatalog(const std::vector<CameraCatalogEntry>& catalog,
                       std::string* payload);
std::optional<std::vector<CameraCatalogEntry>> UnpackCameraCatalog(
    const std::string& payload);

// The device request phase (microphone and/or camera; DeviceRequests): the
// request, the app's consent and the request's end use kDeviceRequest,
// kDeviceConsent and kDeviceRequestEnded.
bool PackDeviceRequest(const DeviceRequestInfo& info, std::string* payload);
std::optional<DeviceRequestInfo> UnpackDeviceRequest(const std::string& payload);

// An empty device denies.
// The app's answer: one device per requested kind, or none (a denial).
bool PackDeviceConsent(guest::Owner owner, const DeviceSelection& selection,
                       std::string* payload);
std::optional<std::pair<guest::Owner, DeviceSelection>> UnpackDeviceConsent(
    const std::string& payload);

struct CameraRequestEnd {
  guest::Owner owner;
  CaptureRequestOutcome outcome;
  CaptureEndReason reason;
};
bool PackCameraRequestEnd(const CameraRequestEnd& end, std::string* payload);
std::optional<CameraRequestEnd> UnpackCameraRequestEnd(const std::string& payload);

bool PackCameraStart(const CameraStreamInfo& info, std::string* payload);
std::optional<CameraStreamInfo> UnpackCameraStart(const std::string& payload);

bool PackCameraStarted(guest::Owner owner, const VideoStartSettings& settings,
                       std::string* payload);
std::optional<std::pair<guest::Owner, VideoStartSettings>> UnpackCameraStarted(
    const std::string& payload);

bool PackCameraFail(guest::Owner owner, CaptureStartFailure failure,
                    std::string* payload);
std::optional<std::pair<guest::Owner, CaptureStartFailure>> UnpackCameraFail(
    const std::string& payload);

bool PackCameraMute(guest::Owner owner, bool muted, std::string* payload);
std::optional<std::pair<guest::Owner, bool>> UnpackCameraMute(
    const std::string& payload);

struct CameraEnd {
  guest::Owner owner;
  CaptureEndReason reason;
};
bool PackCameraEnd(const CameraEnd& end, std::string* payload);
std::optional<CameraEnd> UnpackCameraEnd(const std::string& payload);

// One submitted lease. The capture time is on the guest session clock.
struct CameraFrameNotice {
  VideoFrameCredit credit;
  VideoFrameFormat format;
  uint64_t session_us;
  // The app's SetColorSpace (v3 section 2, formats); camera and display.
  VideoColorSpace color_space = VideoColorSpace::kBt709Limited;
};
bool PackCameraFrame(const CameraFrameNotice& frame, std::string* payload);
std::optional<CameraFrameNotice> UnpackCameraFrame(const std::string& payload);
// The receipt names exactly the credit the guest is returning.
bool PackCameraCredit(const VideoFrameCredit& credit, std::string* payload);
std::optional<VideoFrameCredit> UnpackCameraCredit(const std::string& payload);

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_GUEST_CAMERA_CONTROL_H_
