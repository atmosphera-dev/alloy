// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_display_control.h"

#include <vector>

namespace alloy::capture {
namespace {

std::optional<bool> ParseFlag(const std::string& field) {
  if (field == "0" || field == "1") {
    return field == "1";
  }
  return std::nullopt;
}

std::optional<DisplaySurface> ParseSurface(const std::string& field) {
  unsigned value = 0;
  if (!base::StringToUint(field, &value) ||
      value > static_cast<unsigned>(DisplaySurface::kBrowser)) {
    return std::nullopt;
  }
  return static_cast<DisplaySurface>(value);
}

std::string SurfaceField(DisplaySurface surface) {
  return std::to_string(static_cast<unsigned>(surface));
}

}  // namespace

bool PackDisplayRequest(const DisplayRequestInfo& info, std::string* payload) {
  return PackCaptureControl(
      info.owner,
      {info.origin, info.embedding_origin, info.main_frame ? "1" : "0",
       info.user_gesture ? "1" : "0", info.audio_requested ? "1" : "0",
       info.preferred_surface ? SurfaceField(*info.preferred_surface) : ""},
      payload);
}

std::optional<DisplayRequestInfo> UnpackDisplayRequest(
    const std::string& payload) {
  std::vector<std::string> fields;
  const auto owner = UnpackCaptureControl(payload, 6, &fields);
  if (!owner) {
    return std::nullopt;
  }
  const auto main_frame = ParseFlag(fields[6]);
  const auto gesture = ParseFlag(fields[7]);
  const auto audio = ParseFlag(fields[8]);
  const auto surface = fields[9].empty() ? std::nullopt : ParseSurface(fields[9]);
  if (!main_frame || !gesture || !audio || (!fields[9].empty() && !surface)) {
    return std::nullopt;
  }
  DisplayRequestInfo info;
  info.owner = *owner;
  info.origin = std::move(fields[4]);
  info.embedding_origin = std::move(fields[5]);
  info.main_frame = *main_frame;
  info.user_gesture = *gesture;
  info.audio_requested = *audio;
  info.preferred_surface = surface;
  return info;
}

bool PackDisplayConsent(guest::Owner owner,
                        const std::optional<DisplaySelection>& selection,
                        std::string* payload) {
  if (!selection) {
    return PackCaptureControl(owner, {"", "", "", ""}, payload);
  }
  return !selection->source.id.empty() &&
         PackCaptureControl(owner,
                            {selection->source.id, selection->source.label,
                             SurfaceField(selection->source.surface),
                             selection->with_audio ? "1" : "0"},
                            payload);
}

std::optional<std::pair<guest::Owner, std::optional<DisplaySelection>>>
UnpackDisplayConsent(const std::string& payload) {
  std::vector<std::string> fields;
  const auto owner = UnpackCaptureControl(payload, 4, &fields);
  if (!owner) {
    return std::nullopt;
  }
  if (fields[4].empty()) {
    if (!fields[5].empty() || !fields[6].empty() || !fields[7].empty()) {
      return std::nullopt;
    }
    return std::make_pair(*owner, std::optional<DisplaySelection>());
  }
  const auto surface = ParseSurface(fields[6]);
  const auto audio = ParseFlag(fields[7]);
  if (!surface || !audio) {
    return std::nullopt;
  }
  return std::make_pair(
      *owner, std::optional<DisplaySelection>(DisplaySelection{
                  {std::move(fields[4]), std::move(fields[5]), *surface},
                  *audio}));
}

bool PackDisplayStart(const DisplayStreamInfo& info, std::string* payload) {
  return !info.source.id.empty() &&
         PackCaptureControl(info.owner,
                            {info.source.id, info.source.label,
                             SurfaceField(info.source.surface),
                             std::to_string(info.request_id)},
                            payload);
}

std::optional<DisplayStreamInfo> UnpackDisplayStart(const std::string& payload) {
  std::vector<std::string> fields;
  const auto owner = UnpackCaptureControl(payload, 4, &fields);
  uint64_t request = 0;
  const auto surface = owner ? ParseSurface(fields[6]) : std::nullopt;
  if (!owner || fields[4].empty() || !surface ||
      !base::StringToUint64(fields[7], &request) || !request) {
    return std::nullopt;
  }
  return DisplayStreamInfo{
      *owner, {std::move(fields[4]), std::move(fields[5]), *surface}, request};
}

bool PackDisplayAudioRing(guest::Owner owner,
                          const AudioStartSettings& settings,
                          std::string* payload) {
  return IsValidAudioStartSettings(settings) &&
         PackCaptureControl(owner,
                            {std::to_string(settings.channels),
                             std::to_string(settings.capacity)},
                            payload);
}

std::optional<std::pair<guest::Owner, AudioStartSettings>>
UnpackDisplayAudioRing(const std::string& payload) {
  std::vector<std::string> fields;
  const auto owner = UnpackCaptureControl(payload, 2, &fields);
  int channels = 0;
  size_t capacity = 0;
  if (!owner || !base::StringToInt(fields[4], &channels) ||
      !base::StringToSizeT(fields[5], &capacity)) {
    return std::nullopt;
  }
  const AudioStartSettings settings{channels, capacity};
  if (!IsValidAudioStartSettings(settings)) {
    return std::nullopt;
  }
  return std::make_pair(*owner, settings);
}

bool PackDisplayOwner(guest::Owner owner, std::string* payload) {
  return PackCaptureControl(owner, {}, payload);
}

std::optional<guest::Owner> UnpackDisplayOwner(const std::string& payload) {
  std::vector<std::string> fields;
  return UnpackCaptureControl(payload, 0, &fields);
}

}  // namespace alloy::capture
