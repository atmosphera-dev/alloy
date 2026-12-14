// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/public_capture_model.h"

#include <utility>

#include "base/no_destructor.h"
#include "brave/alloy/guest/capture/native_audio_input.h"

namespace alloy::capture {
namespace {

bool IsDeviceKind(uint32_t kind) {
  return kind == kCaptureKindMicrophone || kind == kCaptureKindCamera;
}

}  // namespace

std::optional<PublicDevice> MakePublicDevice(uint32_t kind,
                                             std::string id,
                                             std::string label,
                                             std::string group_id) {
  if (!IsDeviceKind(kind) || id.empty()) {
    return std::nullopt;
  }
  PublicDevice device;
  device.kind = kind;
  device.id = std::move(id);
  device.label = std::move(label);
  device.group_id = std::move(group_id);
  return device;
}

bool AddPublicAudioFormat(PublicDevice& device, int sample_rate, int channels) {
  if (device.kind != kCaptureKindMicrophone || device.channels ||
      sample_rate != kMicrophoneSampleRate || (channels != 1 && channels != 2)) {
    return false;
  }
  device.channels = channels;
  return true;
}

bool AddPublicVideoFormat(PublicDevice& device, VideoStreamFormat format) {
  if (device.kind != kCaptureKindCamera || !IsValidVideoStreamFormat(format) ||
      !ToChromiumCameraFormat(format)) {
    return false;
  }
  device.formats.push_back(format);
  return true;
}

std::optional<std::vector<MicrophoneDevice>> ToMicrophoneCatalog(
    base::span<const PublicDevice> devices) {
  std::vector<MicrophoneDevice> catalog;
  for (const auto& device : devices) {
    if (device.kind != kCaptureKindMicrophone || !device.channels) {
      return std::nullopt;
    }
    catalog.push_back({device.id, device.label, *device.channels});
  }
  if (!IsValidMicrophoneCatalog(catalog)) {
    return std::nullopt;
  }
  return catalog;
}

std::optional<std::vector<CameraCatalogEntry>> ToCameraCatalog(
    base::span<const PublicDevice> devices) {
  std::vector<CameraCatalogEntry> catalog;
  for (const auto& device : devices) {
    if (device.kind != kCaptureKindCamera) {
      return std::nullopt;
    }
    catalog.push_back({device.id, device.label, device.group_id, device.formats});
  }
  if (!IsValidCameraCatalog(catalog)) {
    return std::nullopt;
  }
  return catalog;
}

bool SelectPublicDevice(PublicSelection& selection,
                        uint32_t kind,
                        std::string device_id) {
  if (!IsDeviceKind(kind) || device_id.empty()) {
    return false;
  }
  (kind == kCaptureKindMicrophone ? selection.devices.microphone
                                  : selection.devices.camera) =
      std::move(device_id);
  return true;
}

bool SelectPublicDisplay(PublicSelection& selection, DisplaySelection display) {
  // The surface and audio are checked against the request on Allow.
  if (display.source.id.empty()) {
    return false;
  }
  selection.display = std::move(display);
  return true;
}

uint32_t DeviceRequestKinds(const DeviceRequestInfo& info) {
  return (info.microphones.empty() ? 0 : kCaptureKindMicrophone) |
         (info.cameras.empty() ? 0 : kCaptureKindCamera);
}

uint32_t DisplayRequestKinds(const DisplayRequestInfo& info) {
  return kCaptureKindDisplayVideo |
         (info.audio_requested ? kCaptureKindDisplayAudio : 0);
}

const std::vector<std::string>& RequestedDeviceIds(const DeviceRequestInfo& info,
                                                   uint32_t kind) {
  static const base::NoDestructor<std::vector<std::string>> kNone;
  return kind == kCaptureKindMicrophone ? info.requested.microphones
         : kind == kCaptureKindCamera   ? info.requested.cameras
                                        : *kNone;
}

bool IsExactDeviceRequest(const DeviceRequestInfo& info) {
  return info.requested.microphone_exact || info.requested.camera_exact;
}

UnboundGate::UnboundGate(uint32_t bound_kinds) : pending_kinds_(bound_kinds) {}

void UnboundGate::AppUnbound() {
  if (!reason_) {
    reason_ = CaptureEndReason::kUnbound;
  }
}

void UnboundGate::ViewEnded(CaptureEndReason reason) {
  if (!reason_) {
    reason_ = reason;
  }
}

void UnboundGate::KindUnbound(uint32_t kind) {
  pending_kinds_ &= ~kind;
}

std::optional<CaptureEndReason> UnboundGate::Take() {
  if (taken_ || pending_kinds_ || !reason_) {
    return std::nullopt;
  }
  taken_ = true;
  return reason_;
}

CaptureBindingRegistry::CaptureBindingRegistry() = default;
CaptureBindingRegistry::~CaptureBindingRegistry() = default;

bool CaptureBindingRegistry::Claim(int view) {
  base::AutoLock lock(lock_);
  return bound_.insert(view).second;
}

void CaptureBindingRegistry::Release(int view) {
  base::AutoLock lock(lock_);
  bound_.erase(view);
}

GuestFeedQueue::GuestFeedQueue() = default;
GuestFeedQueue::~GuestFeedQueue() = default;

void GuestFeedQueue::Run(Operation operation) {
  if (!ready_) {
    queued_.push_back(std::move(operation));
  } else if (feed_) {
    std::move(operation).Run(*feed_);
  }
}

void GuestFeedQueue::Ready(std::shared_ptr<GuestCaptureFeed> feed) {
  if (std::exchange(ready_, true)) {
    return;
  }
  feed_ = std::move(feed);
  auto queued = std::move(queued_);
  for (auto& operation : queued) {
    Run(std::move(operation));
  }
}

}  // namespace alloy::capture
