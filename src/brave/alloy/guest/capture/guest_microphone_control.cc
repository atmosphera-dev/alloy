// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_microphone_control.h"

#include <utility>
#include <vector>

#include "brave/alloy/guest/capture/guest_camera_control.h"

namespace alloy::capture {

// A microphone request carries the camera request's fields.
bool PackMicrophoneRequest(const MicrophoneRequestInfo& info,
                           std::string* payload) {
  return PackCameraRequest({info.owner, info.origin, info.embedding_origin,
                            info.main_frame, info.user_gesture,
                            info.candidates},
                           payload);
}

std::optional<MicrophoneRequestInfo> UnpackMicrophoneRequest(
    const std::string& payload) {
  auto request = UnpackCameraRequest(payload);
  if (!request) {
    return std::nullopt;
  }
  return MicrophoneRequestInfo{request->owner, std::move(request->origin),
                               std::move(request->embedding_origin),
                               request->main_frame, request->user_gesture,
                               std::move(request->candidates)};
}

bool PackMicrophoneStart(const MicrophoneStreamInfo& info,
                         std::string* payload) {
  return !info.device.empty() &&
         PackCaptureControl(info.owner,
                            {info.device, std::to_string(info.channels),
                             std::to_string(info.request_id)},
                            payload);
}

std::optional<MicrophoneStreamInfo> UnpackMicrophoneStart(
    const std::string& payload) {
  std::vector<std::string> fields;
  const auto owner = UnpackCaptureControl(payload, 3, &fields);
  MicrophoneStreamInfo info;
  if (!owner || fields[4].empty() ||
      !base::StringToInt(fields[5], &info.channels) ||
      (info.channels != 1 && info.channels != 2) ||
      !base::StringToUint64(fields[6], &info.request_id)) {
    return std::nullopt;
  }
  info.owner = *owner;
  info.device = std::move(fields[4]);
  return info;
}

}  // namespace alloy::capture
