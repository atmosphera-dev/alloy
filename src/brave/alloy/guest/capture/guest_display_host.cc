// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_display_host.h"

#include <utility>

#include "base/functional/bind.h"
#include "brave/alloy/guest/capture/guest_camera_control.h"
#include "brave/alloy/guest/capture/guest_display_control.h"

namespace alloy::capture {

GuestDisplayHost::GuestDisplayHost(
    std::shared_ptr<const guest::media::SessionClock> clock,
    Event event,
    FrameSink frames,
    MuteSink mute,
    StreamControl stop,
    StreamControl device_error)
    : clock_(std::move(clock)),
      event_(std::move(event)),
      frames_(std::move(frames)),
      mute_(std::move(mute)),
      stop_(std::move(stop)),
      device_error_(std::move(device_error)) {}

GuestDisplayHost::~GuestDisplayHost() = default;

GuestDisplayHost::Stream* GuestDisplayHost::Find(const guest::Owner& owner) {
  const auto found = streams_.find(owner.generation);
  return found != streams_.end() && found->second.info.owner == owner
             ? &found->second
             : nullptr;
}

GuestDisplayHost::Stream* GuestDisplayHost::FindLive(const std::string& payload) {
  const auto owner = UnpackDisplayOwner(payload);
  auto* stream = owner ? Find(*owner) : nullptr;
  return stream && stream->capacity ? stream : nullptr;
}

void GuestDisplayHost::OnCaptureRequest(const DisplayRequestInfo& info,
                                        std::shared_ptr<DisplayConsent> consent) {
  std::string payload;
  if (!PackDisplayRequest(info, &payload) ||
      !event_(kDisplayRequest, std::move(payload))) {
    consent->Deny();
    return;
  }
  requests_.insert_or_assign(info.owner.request,
                             Request{info.owner, std::move(consent)});
}

bool GuestDisplayHost::Consent(const std::string& payload) {
  auto answer = UnpackDisplayConsent(payload);
  const auto found = answer ? requests_.find(answer->first.request)
                            : requests_.end();
  if (found == requests_.end() || found->second.owner != answer->first ||
      !found->second.consent) {
    return false;
  }
  if (!answer->second) {
    // Keep the owner: the request still ends exactly once, after its answer.
    std::move(found->second.consent)->Deny();
    return true;
  }
  // An invalid selection leaves the request pending, as for the app's own
  // Allow; the app may answer again.
  if (!found->second.consent->Allow(std::move(*answer->second))) {
    return false;
  }
  found->second.consent.reset();
  return true;
}

void GuestDisplayHost::OnCaptureRequestEnded(uint64_t request_id,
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
    event_(kDisplayRequestEnded, std::move(payload));
  }
}

void GuestDisplayHost::OnVideoStreamStart(const DisplayStreamInfo& info,
                                          scoped_refptr<VideoStreamStart> reply) {
  std::string payload;
  if (!PackDisplayStart(info, &payload) ||
      !event_(kDisplayStart, std::move(payload))) {
    reply->Fail(CaptureStartFailure::kError);
    return;
  }
  streams_.insert_or_assign(info.owner.generation,
                            Stream{info, std::move(reply)});
}

bool GuestDisplayHost::Started(const std::string& payload) {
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

bool GuestDisplayHost::Fail(const std::string& payload) {
  const auto failed = UnpackCameraFail(payload);
  auto* stream = failed ? Find(failed->first) : nullptr;
  if (!stream || !stream->reply) {
    return false;
  }
  return std::move(stream->reply)->Fail(failed->second);
}

bool GuestDisplayHost::Mute(const std::string& payload) {
  const auto mute = UnpackCameraMute(payload);
  auto* stream = mute ? Find(mute->first) : nullptr;
  return stream && stream->capacity &&
         mute_(stream->info.owner.generation, mute->second);
}

bool GuestDisplayHost::Stop(const std::string& payload) {
  auto* stream = FindLive(payload);
  return stream && stop_(stream->info.owner.generation);
}

bool GuestDisplayHost::DeviceError(const std::string& payload) {
  auto* stream = FindLive(payload);
  return stream && device_error_(stream->info.owner.generation);
}

void GuestDisplayHost::Frame(const std::string& payload,
                             base::ScopedFD fd,
                             Receipt receipt) {
  const auto notice = UnpackCameraFrame(payload);
  auto* stream = notice ? Find(notice->credit.owner) : nullptr;
  const auto layout = notice ? VideoFrameLayout::ForFormat(notice->format)
                             : std::nullopt;
  const auto captured = notice ? clock_->ToTimeTicks(notice->session_us)
                               : std::nullopt;
  std::string credit;
  // Any valid size and pixel format, per frame.
  if (!stream || !stream->capacity || !layout || !captured ||
      notice->credit.slot >= stream->capacity ||
      notice->credit.token <= stream->last_token ||
      *captured < stream->last_capture ||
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

void GuestDisplayHost::OnAudioStreamStart(const DisplayStreamInfo& info,
                                          scoped_refptr<AudioStreamStart> reply) {
  reply->Fail(CaptureStartFailure::kError);
}

void GuestDisplayHost::OnRefreshRequested(uint64_t stream_id) {
  const auto found = streams_.find(stream_id);
  std::string payload;
  if (found != streams_.end() &&
      PackDisplayOwner(found->second.info.owner, &payload)) {
    event_(kDisplayRefresh, std::move(payload));
  }
}

void GuestDisplayHost::OnStreamEnded(uint64_t stream_id,
                                     CaptureEndReason reason) {
  const auto found = streams_.find(stream_id);
  if (found == streams_.end()) {
    return;
  }
  const auto owner = found->second.info.owner;
  streams_.erase(found);
  std::string payload;
  if (PackCameraEnd({owner, reason}, &payload)) {
    event_(kDisplayEnd, std::move(payload));
  }
}

void GuestDisplayHost::OnUnbound() {
  for (auto& [id, request] : requests_) {
    if (request.consent) {
      request.consent->Cancel();
    }
  }
  requests_.clear();
  streams_.clear();
  event_(kDisplayUnbound, {});
}

}  // namespace alloy::capture
