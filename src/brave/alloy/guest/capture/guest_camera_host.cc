// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_camera_host.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <algorithm>
#include <utility>

#include "base/compiler_specific.h"
#include "base/memory/ptr_util.h"
#include "base/functional/bind.h"
#include "brave/alloy/guest/capture/guest_camera_control.h"

namespace alloy::capture {
namespace {
constexpr int kSlotSeals =
    F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE | F_SEAL_SEAL;
}  // namespace

std::unique_ptr<SealedFrameMapping> SealedFrameMapping::Map(
    const base::ScopedFD& fd, size_t bytes) {
  struct stat info;
  const int seals = fd.is_valid() ? fcntl(fd.get(), F_GET_SEALS) : -1;
  if (!bytes || seals < 0 || (seals & kSlotSeals) != kSlotSeals ||
      fstat(fd.get(), &info) || !S_ISREG(info.st_mode) || info.st_size < 0 ||
      static_cast<size_t>(info.st_size) < bytes) {
    return nullptr;
  }
  const void* data = mmap(nullptr, bytes, PROT_READ, MAP_SHARED, fd.get(), 0);
  if (data == MAP_FAILED) {
    return nullptr;
  }
  return base::WrapUnique(new SealedFrameMapping(data, bytes));
}

SealedFrameMapping::SealedFrameMapping(const void* data, size_t size)
    : data_(data), size_(size) {}

SealedFrameMapping::~SealedFrameMapping() {
  munmap(const_cast<void*>(data_), size_);
}

base::span<const uint8_t> SealedFrameMapping::bytes() const {
  // SAFETY: Map() mapped exactly `size_` readable bytes, unmapped only here.
  return UNSAFE_BUFFERS(base::span(static_cast<const uint8_t*>(data_), size_));
}

GuestCameraHost::GuestCameraHost(
    std::shared_ptr<const guest::media::SessionClock> clock, Event event,
    FrameSink frames, MuteSink mute)
    : clock_(std::move(clock)), event_(std::move(event)),
      frames_(std::move(frames)), mute_(std::move(mute)) {}

GuestCameraHost::~GuestCameraHost() = default;

GuestCameraHost::Stream* GuestCameraHost::Find(const guest::Owner& owner) {
  const auto found = streams_.find(owner.generation);
  return found != streams_.end() && found->second.info.owner == owner
             ? &found->second
             : nullptr;
}

void GuestCameraHost::OnCaptureRequest(const CameraRequestInfo& info,
                                       std::shared_ptr<CameraConsent> consent) {
  std::string payload;
  if (!PackCameraRequest(info, &payload) ||
      !event_(kCameraRequest, std::move(payload))) {
    consent->Deny();
    return;
  }
  requests_.insert_or_assign(info.owner.request,
                             Request{info.owner, std::move(consent)});
}

bool GuestCameraHost::Consent(const std::string& payload) {
  const auto answer = UnpackCameraConsent(payload);
  const auto found = answer ? requests_.find(answer->first.request)
                            : requests_.end();
  if (found == requests_.end() || found->second.owner != answer->first ||
      !found->second.consent) {
    return false;
  }
  // Keep the owner: the request still ends exactly once, after its answer.
  auto consent = std::move(found->second.consent);
  if (answer->second.empty()) {
    consent->Deny();
    return true;
  }
  return consent->Allow(answer->second);
}

void GuestCameraHost::OnCaptureRequestEnded(uint64_t request_id,
                                            CaptureRequestOutcome outcome,
                                            CaptureEndReason reason) {
  const auto found = requests_.find(request_id);
  if (found == requests_.end()) {
    return;
  }
  const auto owner = found->second.owner;
  if (found->second.consent) {
    found->second.consent->Cancel();
  }
  requests_.erase(found);
  std::string payload;
  if (PackCameraRequestEnd({owner, outcome, reason}, &payload)) {
    event_(kCameraRequestEnded, std::move(payload));
  }
}

void GuestCameraHost::OnStreamStart(const CameraStreamInfo& info,
                                    scoped_refptr<VideoStreamStart> reply) {
  std::string payload;
  if (!PackCameraStart(info, &payload) ||
      !event_(kCameraStart, std::move(payload))) {
    reply->Fail(CaptureStartFailure::kError);
    return;
  }
  streams_.insert_or_assign(info.owner.generation, Stream{info, std::move(reply)});
}

bool GuestCameraHost::Started(const std::string& payload) {
  const auto started = UnpackCameraStarted(payload);
  auto* stream = started ? Find(started->first) : nullptr;
  if (!stream || !stream->reply) {
    return false;
  }
  auto reply = std::move(stream->reply);
  if (!reply->Started(started->second.actual_format, started->second.capacity)) {
    // The app's own start already validated this; keep the start exactly once.
    reply->Fail(CaptureStartFailure::kError);
    return false;
  }
  stream->capacity = started->second.capacity;
  return true;
}

bool GuestCameraHost::Fail(const std::string& payload) {
  const auto failed = UnpackCameraFail(payload);
  auto* stream = failed ? Find(failed->first) : nullptr;
  if (!stream || !stream->reply) {
    return false;
  }
  auto reply = std::move(stream->reply);
  return reply->Fail(failed->second);
}

bool GuestCameraHost::Mute(const std::string& payload) {
  const auto mute = UnpackCameraMute(payload);
  auto* stream = mute ? Find(mute->first) : nullptr;
  return stream && stream->capacity &&
         mute_(stream->info.owner.generation, mute->second);
}

void GuestCameraHost::Frame(const std::string& payload, base::ScopedFD fd,
                            Receipt receipt) {
  const auto notice = UnpackCameraFrame(payload);
  auto* stream = notice ? Find(notice->credit.owner) : nullptr;
  const auto layout = notice ? VideoFrameLayout::ForFormat(notice->format)
                             : std::nullopt;
  const auto captured = notice ? clock_->ToTimeTicks(notice->session_us)
                               : std::nullopt;
  std::string credit;
  if (!stream || !stream->capacity || !layout || !captured ||
      notice->credit.slot >= stream->capacity ||
      notice->credit.token <= stream->last_token ||
      *captured < stream->last_capture ||
      !std::ranges::contains(stream->info.formats, notice->format,
                             &VideoStreamFormat::frame) ||
      !PackCameraCredit(notice->credit, &credit)) {
    std::move(receipt).Run(false, {});
    return;
  }
  auto mapping = SealedFrameMapping::Map(fd, layout->bytes);
  if (!mapping) {
    std::move(receipt).Run(false, {});
    return;
  }
  fd.reset();
  stream->last_token = notice->credit.token;
  stream->last_capture = *captured;
  const auto bytes = mapping->bytes();
  frames_({stream->info.owner.generation, notice->format, bytes, *captured,
           base::BindOnce(
               [](std::unique_ptr<SealedFrameMapping>, Receipt receipt,
                  std::string credit) {
                 std::move(receipt).Run(true, std::move(credit));
               },
               std::move(mapping), std::move(receipt), std::move(credit))});
}

void GuestCameraHost::OnStreamEnded(uint64_t stream_id, CaptureEndReason reason) {
  const auto found = streams_.find(stream_id);
  if (found == streams_.end()) {
    return;
  }
  const auto owner = found->second.info.owner;
  streams_.erase(found);
  std::string payload;
  if (PackCameraEnd({owner, reason}, &payload)) {
    event_(kCameraEnd, std::move(payload));
  }
}

void GuestCameraHost::OnUnbound() {
  for (auto& [id, request] : requests_) {
    if (request.consent) {
      request.consent->Cancel();
    }
  }
  requests_.clear();
  streams_.clear();
  event_(kCameraUnbound, {});
}

}  // namespace alloy::capture
