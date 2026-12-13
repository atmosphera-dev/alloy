// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_microphone_control.h"

#include <utility>
#include <vector>

#include "brave/alloy/guest/capture/guest_camera_control.h"

namespace alloy::capture {

bool PackMicrophoneCatalog(const std::vector<MicrophoneDevice>& devices,
                           std::string* payload) {
  std::vector<std::string> fields;
  for (const auto& device : devices) {
    fields.push_back(device.id);
    fields.push_back(device.label);
    fields.push_back(std::to_string(device.channels));
  }
  std::string list;
  return guest::PackFields(fields, &list) &&
         guest::PackFields({std::to_string(devices.size()), std::move(list)},
                           payload);
}

std::optional<std::vector<MicrophoneDevice>> UnpackMicrophoneCatalog(
    const std::string& payload) {
  std::vector<std::string> fields;
  unsigned count = 0;
  if (!guest::UnpackFields(payload, 2, &fields) ||
      !base::StringToUint(fields[0], &count) ||
      count > fields[1].size() / 12 ||
      !guest::UnpackFields(std::string(fields[1]), 3u * count, &fields)) {
    return std::nullopt;
  }
  std::vector<MicrophoneDevice> devices;
  for (unsigned i = 0; i < count; ++i) {
    int channels = 0;
    if (!base::StringToInt(fields[i * 3 + 2], &channels)) {
      return std::nullopt;
    }
    devices.push_back({fields[i * 3], fields[i * 3 + 1], channels});
  }
  return devices;
}

// A microphone request carries the camera request's fields.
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
