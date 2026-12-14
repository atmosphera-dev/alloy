// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_camera_control.h"

#include <cmath>
#include <utility>

#include "brave/alloy/guest/capture/guest_display_control.h"
#include "brave/alloy/guest/capture/guest_microphone_control.h"

namespace alloy::capture {
namespace {

// A nested list keeps a variable number of strings in one field.
bool PackList(const std::vector<std::string>& items, std::string* out) {
  std::string list;
  return guest::PackFields(items, &list) &&
         guest::PackFields({std::to_string(items.size()), std::move(list)}, out);
}

std::optional<std::vector<std::string>> UnpackList(const std::string& field) {
  std::vector<std::string> outer;
  unsigned count = 0;
  if (!guest::UnpackFields(field, 2, &outer) ||
      !base::StringToUint(outer[0], &count) || count > outer[1].size()) {
    return std::nullopt;
  }
  std::vector<std::string> items;
  if (count && !guest::UnpackFields(outer[1], count, &items)) {
    return std::nullopt;
  }
  if (!count && !outer[1].empty() &&
      !guest::UnpackFields(outer[1], 0, &items)) {
    return std::nullopt;
  }
  return items;
}

template <typename Enum>
std::optional<Enum> ParseEnum(const std::string& field, Enum last) {
  unsigned value = 0;
  if (!base::StringToUint(field, &value) ||
      value > static_cast<unsigned>(last)) {
    return std::nullopt;
  }
  return static_cast<Enum>(value);
}

std::string EnumField(auto value) {
  return std::to_string(static_cast<unsigned>(value));
}

bool PackFormat(const VideoStreamFormat& format, std::string* out) {
  return guest::PackFields(
      {std::to_string(format.frame.width), std::to_string(format.frame.height),
       EnumField(format.frame.pixel_format),
       base::NumberToString(static_cast<double>(format.frame_rate))},
      out);
}

std::optional<VideoStreamFormat> UnpackFormat(const std::string& field) {
  std::vector<std::string> fields;
  VideoStreamFormat format{};
  double rate = 0;
  if (!guest::UnpackFields(field, 4, &fields) ||
      !base::StringToInt(fields[0], &format.frame.width) ||
      !base::StringToInt(fields[1], &format.frame.height) ||
      !base::StringToDouble(fields[3], &rate) || !std::isfinite(rate) ||
      rate <= 0) {
    return std::nullopt;
  }
  const auto pixel = ParseEnum(fields[2], VideoPixelFormat::kYuy2);
  if (!pixel || format.frame.width <= 0 || format.frame.height <= 0) {
    return std::nullopt;
  }
  format.frame.pixel_format = *pixel;
  format.frame_rate = static_cast<float>(rate);
  return format;
}

bool PackFormats(const std::vector<VideoStreamFormat>& formats, std::string* out) {
  std::vector<std::string> items;
  for (const auto& format : formats) {
    if (!PackFormat(format, &items.emplace_back())) {
      return false;
    }
  }
  return PackList(items, out);
}

std::optional<std::vector<VideoStreamFormat>> UnpackFormats(const std::string& field) {
  const auto items = UnpackList(field);
  if (!items) {
    return std::nullopt;
  }
  std::vector<VideoStreamFormat> formats;
  for (const auto& item : *items) {
    auto format = UnpackFormat(item);
    if (!format) {
      return std::nullopt;
    }
    formats.push_back(*format);
  }
  return formats;
}

std::optional<bool> ParseFlag(const std::string& field) {
  if (field == "0" || field == "1") {
    return field == "1";
  }
  return std::nullopt;
}

}  // namespace

bool IsCaptureEndEvent(std::string_view operation) {
  return operation == kDeviceRequestEnded || operation == kMicrophoneEnd ||
         operation == kMicrophoneUnbound || operation == kCameraEnd ||
         operation == kCameraUnbound ||
         operation == kDisplayEnd || operation == kDisplayRequestEnded ||
         operation == kDisplayUnbound;
}

struct CaptureUnbindAnswers::Pending {
  std::set<std::string, std::less<>> unbound;
  base::OnceClosure answer;
};

CaptureUnbindAnswers::CaptureUnbindAnswers() = default;
CaptureUnbindAnswers::~CaptureUnbindAnswers() = default;

void CaptureUnbindAnswers::Add(std::set<std::string, std::less<>> unbound,
                               base::OnceClosure answer) {
  pending_.push_back({std::move(unbound), std::move(answer)});
  AnswerReady();
}

void CaptureUnbindAnswers::Unbound(std::string_view operation) {
  for (auto& pending : pending_) {
    if (const auto found = pending.unbound.find(operation);
        found != pending.unbound.end()) {
      pending.unbound.erase(found);
      break;
    }
  }
  AnswerReady();
}

void CaptureUnbindAnswers::Flush() {
  for (auto& pending : pending_) {
    pending.unbound.clear();
  }
  AnswerReady();
}

void CaptureUnbindAnswers::AnswerReady() {
  // An answer may add another unbind; take each from the front first.
  while (!pending_.empty() && pending_.front().unbound.empty()) {
    auto answer = std::move(pending_.front().answer);
    pending_.pop_front();
    if (answer) {
      std::move(answer).Run();
    }
  }
}

bool PackCaptureRevoke(const CaptureRevoke& revoke, std::string* payload) {
  return revoke.document && IsValidCaptureKinds(revoke.kinds) &&
         guest::PackFields({std::to_string(revoke.document),
                            std::to_string(revoke.kinds)},
                           payload);
}

std::optional<CaptureRevoke> UnpackCaptureRevoke(const std::string& payload) {
  std::vector<std::string> fields;
  CaptureRevoke revoke;
  unsigned kinds = 0;
  if (!guest::UnpackFields(payload, 2, &fields) ||
      !base::StringToUint64(fields[0], &revoke.document) || !revoke.document ||
      !base::StringToUint(fields[1], &kinds) || !IsValidCaptureKinds(kinds)) {
    return std::nullopt;
  }
  revoke.kinds = kinds;
  return revoke;
}

bool PackCameraCatalog(const std::vector<CameraCatalogEntry>& catalog,
                       std::string* payload) {
  std::vector<std::string> entries;
  for (const auto& entry : catalog) {
    std::string formats;
    if (!PackFormats(entry.formats, &formats) ||
        !guest::PackFields({entry.id, entry.label, entry.group_id, formats},
                           &entries.emplace_back())) {
      return false;
    }
  }
  return PackList(entries, payload);
}

std::optional<std::vector<CameraCatalogEntry>> UnpackCameraCatalog(
    const std::string& payload) {
  const auto entries = UnpackList(payload);
  if (!entries) {
    return std::nullopt;
  }
  std::vector<CameraCatalogEntry> catalog;
  for (const auto& packed : *entries) {
    std::vector<std::string> fields;
    if (!guest::UnpackFields(packed, 4, &fields)) {
      return std::nullopt;
    }
    auto formats = UnpackFormats(fields[3]);
    if (!formats) {
      return std::nullopt;
    }
    catalog.push_back({std::move(fields[0]), std::move(fields[1]),
                       std::move(fields[2]), std::move(*formats)});
  }
  return catalog;
}

bool PackDeviceRequest(const DeviceRequestInfo& info, std::string* payload) {
  std::string microphones;
  std::string cameras;
  std::string requested_microphones;
  std::string requested_cameras;
  return (!info.microphones.empty() || !info.cameras.empty()) &&
         PackList(info.microphones, &microphones) &&
         PackList(info.cameras, &cameras) &&
         PackList(info.requested.microphones, &requested_microphones) &&
         PackList(info.requested.cameras, &requested_cameras) &&
         PackCaptureControl(
             info.owner,
             {info.origin, info.embedding_origin, info.main_frame ? "1" : "0",
              info.user_gesture ? "1" : "0", microphones, cameras,
              requested_microphones,
              info.requested.microphone_exact ? "1" : "0", requested_cameras,
              info.requested.camera_exact ? "1" : "0",
              base::NumberToString(info.catalog_generation)},
             payload);
}

std::optional<DeviceRequestInfo> UnpackDeviceRequest(const std::string& payload) {
  std::vector<std::string> fields;
  const auto owner = UnpackCaptureControl(payload, 11, &fields);
  if (!owner) {
    return std::nullopt;
  }
  const auto main_frame = ParseFlag(fields[6]);
  const auto gesture = ParseFlag(fields[7]);
  auto microphones = UnpackList(fields[8]);
  auto cameras = UnpackList(fields[9]);
  auto requested_microphones = UnpackList(fields[10]);
  const auto microphone_exact = ParseFlag(fields[11]);
  auto requested_cameras = UnpackList(fields[12]);
  const auto camera_exact = ParseFlag(fields[13]);
  uint64_t generation = 0;
  if (!main_frame || !gesture || !microphones || !cameras ||
      (microphones->empty() && cameras->empty()) || !requested_microphones ||
      !microphone_exact || !requested_cameras || !camera_exact ||
      !base::StringToUint64(fields[14], &generation)) {
    return std::nullopt;
  }
  DeviceRequestInfo info;
  info.owner = *owner;
  info.origin = std::move(fields[4]);
  info.embedding_origin = std::move(fields[5]);
  info.main_frame = *main_frame;
  info.user_gesture = *gesture;
  info.microphones = std::move(*microphones);
  info.cameras = std::move(*cameras);
  info.requested = {std::move(*requested_microphones), *microphone_exact,
                    std::move(*requested_cameras), *camera_exact};
  info.catalog_generation = generation;
  return info;
}

bool PackDeviceConsent(guest::Owner owner, const DeviceSelection& selection,
                       std::string* payload) {
  return PackCaptureControl(owner, {selection.microphone, selection.camera},
                            payload);
}

std::optional<std::pair<guest::Owner, DeviceSelection>> UnpackDeviceConsent(
    const std::string& payload) {
  std::vector<std::string> fields;
  const auto owner = UnpackCaptureControl(payload, 2, &fields);
  if (!owner) {
    return std::nullopt;
  }
  return std::make_pair(*owner,
                        DeviceSelection{std::move(fields[4]), std::move(fields[5])});
}

bool PackCameraRequestEnd(const CameraRequestEnd& end, std::string* payload) {
  return PackCaptureControl(
      end.owner, {EnumField(end.outcome), EnumField(end.reason)}, payload);
}

std::optional<CameraRequestEnd> UnpackCameraRequestEnd(
    const std::string& payload) {
  std::vector<std::string> fields;
  const auto owner = UnpackCaptureControl(payload, 2, &fields);
  const auto outcome =
      owner ? ParseEnum(fields[4], CaptureRequestOutcome::kFailed) : std::nullopt;
  const auto reason =
      owner ? ParseEnum(fields[5], CaptureEndReason::kProtocolFault) : std::nullopt;
  if (!outcome || !reason) {
    return std::nullopt;
  }
  return CameraRequestEnd{*owner, *outcome, *reason};
}

bool PackCameraStart(const CameraStreamInfo& info, std::string* payload) {
  std::string format;
  std::string formats;
  return PackFormat(info.requested_format, &format) &&
         PackFormats(info.formats, &formats) &&
         PackCaptureControl(info.owner,
                            {info.device, std::to_string(info.request_id),
                             format, formats},
                            payload);
}

std::optional<CameraStreamInfo> UnpackCameraStart(const std::string& payload) {
  std::vector<std::string> fields;
  const auto owner = UnpackCaptureControl(payload, 4, &fields);
  uint64_t request_id = 0;
  if (!owner || fields[4].empty() ||
      !base::StringToUint64(fields[5], &request_id)) {
    return std::nullopt;
  }
  const auto format = UnpackFormat(fields[6]);
  auto formats = UnpackFormats(fields[7]);
  if (!format || !formats || !std::ranges::contains(*formats, *format)) {
    return std::nullopt;
  }
  return CameraStreamInfo{*owner, std::move(fields[4]), *format,
                          std::move(*formats), request_id};
}

bool PackCameraStarted(guest::Owner owner, const VideoStartSettings& settings,
                       std::string* payload) {
  std::string format;
  return PackFormat(settings.actual_format, &format) &&
         PackCaptureControl(owner, {format, std::to_string(settings.capacity)},
                            payload);
}

std::optional<std::pair<guest::Owner, VideoStartSettings>> UnpackCameraStarted(
    const std::string& payload) {
  std::vector<std::string> fields;
  const auto owner = UnpackCaptureControl(payload, 2, &fields);
  const auto format = owner ? UnpackFormat(fields[4]) : std::nullopt;
  size_t capacity = 0;
  if (!format || !base::StringToSizeT(fields[5], &capacity)) {
    return std::nullopt;
  }
  return std::make_pair(*owner, VideoStartSettings{*format, capacity});
}

bool PackCameraFail(guest::Owner owner, CaptureStartFailure failure,
                    std::string* payload) {
  return PackCaptureControl(owner, {EnumField(failure)}, payload);
}

std::optional<std::pair<guest::Owner, CaptureStartFailure>> UnpackCameraFail(
    const std::string& payload) {
  std::vector<std::string> fields;
  const auto owner = UnpackCaptureControl(payload, 1, &fields);
  const auto failure =
      owner ? ParseEnum(fields[4], CaptureStartFailure::kError) : std::nullopt;
  if (!failure) {
    return std::nullopt;
  }
  return std::make_pair(*owner, *failure);
}

bool PackCameraMute(guest::Owner owner, bool muted, std::string* payload) {
  return PackCaptureControl(owner, {muted ? "1" : "0"}, payload);
}

std::optional<std::pair<guest::Owner, bool>> UnpackCameraMute(
    const std::string& payload) {
  std::vector<std::string> fields;
  const auto owner = UnpackCaptureControl(payload, 1, &fields);
  const auto muted = owner ? ParseFlag(fields[4]) : std::nullopt;
  if (!muted) {
    return std::nullopt;
  }
  return std::make_pair(*owner, *muted);
}

bool PackCameraEnd(const CameraEnd& end, std::string* payload) {
  return PackCaptureControl(end.owner, {EnumField(end.reason)}, payload);
}

std::optional<CameraEnd> UnpackCameraEnd(const std::string& payload) {
  std::vector<std::string> fields;
  const auto owner = UnpackCaptureControl(payload, 1, &fields);
  const auto reason =
      owner ? ParseEnum(fields[4], CaptureEndReason::kProtocolFault) : std::nullopt;
  if (!reason) {
    return std::nullopt;
  }
  return CameraEnd{*owner, *reason};
}

bool PackCameraFrame(const CameraFrameNotice& frame, std::string* payload) {
  const auto& credit = frame.credit;
  return PackCaptureControl(
      credit.owner,
      {std::to_string(credit.token), std::to_string(credit.slot),
       std::to_string(frame.format.width), std::to_string(frame.format.height),
       EnumField(frame.format.pixel_format), std::to_string(frame.session_us),
       EnumField(frame.color_space)},
      payload);
}

std::optional<CameraFrameNotice> UnpackCameraFrame(const std::string& payload) {
  std::vector<std::string> fields;
  const auto owner = UnpackCaptureControl(payload, 7, &fields);
  CameraFrameNotice frame{};
  if (!owner || !base::StringToUint64(fields[4], &frame.credit.token) ||
      !frame.credit.token || !base::StringToSizeT(fields[5], &frame.credit.slot) ||
      !base::StringToInt(fields[6], &frame.format.width) ||
      !base::StringToInt(fields[7], &frame.format.height) ||
      !base::StringToUint64(fields[9], &frame.session_us)) {
    return std::nullopt;
  }
  const auto pixel = ParseEnum(fields[8], VideoPixelFormat::kYuy2);
  const auto color_space = ParseEnum(fields[10], VideoColorSpace::kBt601Full);
  if (!pixel || !color_space) {
    return std::nullopt;
  }
  frame.credit.owner = *owner;
  frame.format.pixel_format = *pixel;
  frame.color_space = *color_space;
  return frame;
}

bool PackCameraCredit(const VideoFrameCredit& credit, std::string* payload) {
  return PackCaptureControl(
      credit.owner,
      {std::to_string(credit.token), std::to_string(credit.slot)}, payload);
}

std::optional<VideoFrameCredit> UnpackCameraCredit(const std::string& payload) {
  std::vector<std::string> fields;
  const auto owner = UnpackCaptureControl(payload, 2, &fields);
  VideoFrameCredit credit{};
  if (!owner || !base::StringToUint64(fields[4], &credit.token) ||
      !credit.token || !base::StringToSizeT(fields[5], &credit.slot)) {
    return std::nullopt;
  }
  credit.owner = *owner;
  return credit;
}

}  // namespace alloy::capture
