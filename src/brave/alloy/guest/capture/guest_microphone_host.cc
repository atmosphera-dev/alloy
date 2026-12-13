// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_microphone_host.h"

#include <utility>
#include <vector>

#include "brave/alloy/guest/capture/guest_camera_control.h"
#include "brave/alloy/guest/capture/guest_display_control.h"
#include "brave/alloy/guest/capture/guest_microphone_control.h"

namespace alloy::capture {

GuestMicrophoneHost::GuestMicrophoneHost(
    std::shared_ptr<const guest::media::SessionClock> clock,
    Event event,
    Sinks sinks)
    : clock_(std::move(clock)),
      event_(std::move(event)),
      sinks_(std::move(sinks)) {}

GuestMicrophoneHost::~GuestMicrophoneHost() = default;

bool GuestMicrophoneHost::SetCatalog(MicrophoneBroker& broker,
                                     MicrophoneBroker::Binding binding,
                                     const std::string& payload) {
  std::vector<std::string> fields;
  unsigned count = 0;
  if (!guest::UnpackFields(payload, 2, &fields) ||
      !base::StringToUint(fields[0], &count) ||
      count > fields[1].size() / 12 ||
      !guest::UnpackFields(std::string(fields[1]), 3u * count, &fields)) {
    return false;
  }
  std::vector<MicrophoneDevice> devices;
  for (unsigned i = 0; i < count; ++i) {
    int channels = 0;
    if (!base::StringToInt(fields[i * 3 + 2], &channels)) {
      return false;
    }
    devices.push_back({fields[i * 3], fields[i * 3 + 1], channels});
  }
  return broker.SetCatalog(binding, std::move(devices));
}

GuestMicrophoneHost::Stream* GuestMicrophoneHost::Find(
    const guest::Owner& owner) {
  const auto found = streams_.find(owner.generation);
  return found != streams_.end() && found->second.info.owner == owner
             ? &found->second
             : nullptr;
}

GuestMicrophoneHost::Stream* GuestMicrophoneHost::FindLive(
    const std::string& payload) {
  const auto owner = UnpackDisplayOwner(payload);
  auto* stream = owner ? Find(*owner) : nullptr;
  return stream && stream->ring ? stream : nullptr;
}

void GuestMicrophoneHost::OnCaptureRequest(
    const MicrophoneRequestInfo& info,
    std::shared_ptr<DeviceConsent> consent) {
  std::string payload;
  if (!PackMicrophoneRequest(info, &payload) ||
      !event_(kMicrophoneRequest, std::move(payload))) {
    consent->Deny();
    return;
  }
  requests_.insert_or_assign(info.owner.request,
                             Request{info.owner, std::move(consent)});
}

bool GuestMicrophoneHost::Consent(const std::string& payload) {
  const auto answer = UnpackCameraConsent(payload);
  const auto found = answer ? requests_.find(answer->first.request)
                            : requests_.end();
  if (found == requests_.end() || found->second.owner != answer->first ||
      !found->second.consent) {
    return false;
  }
  if (answer->second.empty()) {
    // Keep the owner: the request still ends exactly once, after its answer.
    std::move(found->second.consent)->Deny();
    return true;
  }
  // A device that isn't a candidate leaves the request pending, as for the
  // app's own Allow; the app may answer again.
  if (!found->second.consent->Allow(answer->second)) {
    return false;
  }
  found->second.consent.reset();
  return true;
}

void GuestMicrophoneHost::OnCaptureRequestEnded(uint64_t request_id,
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
    event_(kMicrophoneRequestEnded, std::move(payload));
  }
}

void GuestMicrophoneHost::OnAudioStreamStart(
    const MicrophoneStreamInfo& info,
    scoped_refptr<AudioStreamStart> reply) {
  std::string payload;
  if (!PackMicrophoneStart(info, &payload) ||
      !event_(kMicrophoneStart, std::move(payload))) {
    reply->Fail(CaptureStartFailure::kError);
    return;
  }
  streams_.insert_or_assign(info.owner.generation,
                            Stream{info, std::move(reply)});
}

bool GuestMicrophoneHost::MapRing(const std::string& payload,
                                  const base::ScopedFD& fd) {
  const auto ring = UnpackDisplayAudioRing(payload);
  auto* stream = ring ? Find(ring->first) : nullptr;
  if (!stream || !stream->reply || stream->ring) {
    return false;
  }
  auto reply = std::move(stream->reply);
  auto reader = std::make_unique<GuestMicrophoneReader>(
      stream->info.owner, ring->second.channels, ring->second.capacity);
  // The app's Started was valid when it sent the ring; a ring the guest
  // can't map, or a refused Started, still answers the start exactly once.
  if (!reader->Map(fd) ||
      !reply->Started(ring->second.channels, ring->second.capacity)) {
    reply->Fail(CaptureStartFailure::kError);
    return false;
  }
  stream->ring = std::move(reader);
  return true;
}

bool GuestMicrophoneHost::Fail(const std::string& payload) {
  const auto failed = UnpackCameraFail(payload);
  auto* stream = failed ? Find(failed->first) : nullptr;
  return stream && stream->reply &&
         std::move(stream->reply)->Fail(failed->second);
}

bool GuestMicrophoneHost::Samples(const std::string& payload,
                                  std::string* receipt) {
  const auto credit = UnpackGuestMicrophoneCredit(payload);
  auto* stream = credit ? Find(credit->owner) : nullptr;
  if (!stream || !stream->ring || !stream->ring->mapped()) {
    return false;
  }
  auto& ring = *stream->ring;
  const auto limit = ring.Snapshot();
  auto packet = limit ? ring.Read(*credit, *clock_, *limit) : std::nullopt;
  if (ring.invalid()) {
    // 2A (l): a watermark that isn't monotonic or within capacity.
    sinks_.protocol_fault(stream->info.owner.generation);
    return false;
  }
  if (!packet || !PackGuestMicrophoneCredit(*credit, receipt)) {
    return false;
  }
  // The credit describes completion of the copy, not ingress success.
  sinks_.audio(stream->info.owner.generation, std::move(*packet));
  return true;
}

bool GuestMicrophoneHost::Stop(const std::string& payload) {
  auto* stream = FindLive(payload);
  return stream && sinks_.stop(stream->info.owner.generation);
}

bool GuestMicrophoneHost::DeviceError(const std::string& payload) {
  auto* stream = FindLive(payload);
  return stream && sinks_.device_error(stream->info.owner.generation);
}

bool GuestMicrophoneHost::Mute(const std::string& payload) {
  const auto mute = UnpackCameraMute(payload);
  auto* stream = mute ? Find(mute->first) : nullptr;
  return stream && stream->ring && sinks_.mute &&
         sinks_.mute(stream->info.owner.generation, mute->second);
}

// 2A (o): the terminal record is handed over once, synchronously, as the
// stream retires; the ring is snapshotted at that moment (2A (k)).
void GuestMicrophoneHost::OnAudioStreamAccounting(
    uint64_t stream_id,
    CaptureEndReason reason,
    MicrophoneIngressAccounting ingress,
    MicrophonePacketGap app_pending) {
  // The app commits its own loss to the ring's watermark (decision k), so
  // only the ingress results matter here.
  const auto found = streams_.find(stream_id);
  if (found == streams_.end() || !found->second.ring) {
    return;
  }
  // Late packets of a retired stream only release their own credit.
  const auto ring = std::move(found->second.ring);
  if (sinks_.terminal) {
    sinks_.terminal(AudioStreamTerminal(found->second.info.owner, *ring,
                                        ingress, reason, *clock_));
  }
}

void GuestMicrophoneHost::OnStreamEnded(uint64_t stream_id,
                                        CaptureEndReason reason) {
  const auto found = streams_.find(stream_id);
  if (found == streams_.end()) {
    return;
  }
  const auto owner = found->second.info.owner;
  streams_.erase(found);
  std::string payload;
  if (PackCameraEnd({owner, reason}, &payload)) {
    event_(kMicrophoneEnd, std::move(payload));
  }
}

void GuestMicrophoneHost::OnUnbound() {
  for (auto& [id, request] : requests_) {
    if (request.consent) {
      request.consent->Cancel();
    }
  }
  requests_.clear();
  streams_.clear();
  event_(kMicrophoneUnbound, {});
}

}  // namespace alloy::capture
