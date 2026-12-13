// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_microphone_host.h"

#include <utility>

#include "brave/alloy/guest/capture/guest_microphone_control.h"

namespace alloy::capture {

GuestMicrophoneHost::GuestMicrophoneHost(
    std::shared_ptr<const guest::media::SessionClock> clock, Event event,
    guest::ViewReferee::CaptureTerminalSink terminal)
    : clock_(std::move(clock)), event_(std::move(event)),
      terminal_(std::move(terminal)) {}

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
  std::map<std::string, int> channels;
  for (unsigned i = 0; i < count; ++i) {
    int n = 0;
    if (!base::StringToInt(fields[i * 3 + 2], &n) ||
        !channels.emplace(fields[i * 3], n).second) {
      return false;
    }
    devices.push_back({fields[i * 3], fields[i * 3 + 1], n});
  }
  if (!broker.SetCatalog(binding, std::move(devices))) {
    return false;
  }
  channels_ = std::move(channels);
  return true;
}

void GuestMicrophoneHost::RequestConsent(guest::Owner owner,
                                          std::string origin,
                                          std::string device,
                                          base::OnceCallback<void(bool)> reply) {
  std::string payload;
  if (!PackCaptureControl(owner, {origin, device}, &payload) ||
      !event_(kMicrophoneConsent, std::move(payload))) {
    std::move(reply).Run(false);
    return;
  }
  consents_.emplace(owner.request, ConsentRequest{owner, std::move(reply)});
}

bool GuestMicrophoneHost::Consent(const std::string& payload) {
  std::vector<std::string> fields;
  const auto owner = UnpackCaptureControl(payload, 1, &fields);
  if (!owner || (fields[4] != "0" && fields[4] != "1")) {
    return false;
  }
  auto found = consents_.find(owner->request);
  if (found == consents_.end() || found->second.owner != *owner) {
    return false;
  }
  auto reply = std::move(consents_.extract(found).mapped().reply);
  std::move(reply).Run(fields[4] == "1");
  return true;
}

void GuestMicrophoneHost::Start(guest::Owner owner, std::string device,
                                 MicrophoneSamples samples) {
  StartWithFaultHandler(owner, std::move(device), std::move(samples), {});
}

void GuestMicrophoneHost::StartWithFaultHandler(guest::Owner owner,
                                                std::string device,
                                                MicrophoneSamples samples,
                                                base::OnceClosure fault) {
  const auto channels = channels_.find(device);
  std::string payload;
  if (channels == channels_.end() ||
      !PackCaptureControl(owner, {device, std::to_string(channels->second)},
                             &payload) ||
      !event_(kMicrophoneStart, std::move(payload))) {
    if (fault) std::move(fault).Run();
    return;
  }
  streams_.emplace(owner.request,
                   Stream{owner, std::make_unique<GuestMicrophoneReader>(
                                     owner, channels->second,
                                     kDefaultAudioCapacity),
                                 std::move(samples),
                                 std::move(fault)});
}

bool GuestMicrophoneHost::MapRing(const std::string& payload,
                                  const base::ScopedFD& fd) {
  std::vector<std::string> fields;
  auto owner = UnpackCaptureControl(payload, 0, &fields);
  if (!owner) {
    return false;
  }
  const auto found = streams_.find(owner->request);
  return found != streams_.end() && found->second.owner == *owner &&
         found->second.ring->Map(fd);
}

bool GuestMicrophoneHost::Samples(const std::string& payload,
                                  std::string* receipt) {
  auto credit = UnpackGuestMicrophoneCredit(payload);
  if (!credit) {
    return false;
  }
  const auto found = streams_.find(credit->owner.request);
  if (found == streams_.end() || found->second.owner != credit->owner ||
      !found->second.ring->mapped()) {
    return false;
  }
  auto& ring = *found->second.ring;
  const auto limit = ring.Snapshot();
  auto packet = limit ? ring.Read(*credit, *clock_, *limit) : std::nullopt;
  if (ring.invalid()) {
    Fault(credit->owner);
    return false;
  }
  if (!packet || !PackGuestMicrophoneCredit(*credit, receipt)) {
    return false;
  }
  auto samples = found->second.samples;
  samples.Run(std::move(*packet));
  return true;  // Credit describes completion of the copy, not ingress success.
}

void GuestMicrophoneHost::Stop(guest::Owner owner) {
  Retire(owner, true, false, {}, CaptureStopReason::kUnspecified);
}

void GuestMicrophoneHost::Fault(guest::Owner owner) {
  auto found = streams_.find(owner.request);
  if (found != streams_.end() && found->second.owner == owner) {
    auto fault = std::move(found->second.fault);
    if (fault) {
      std::move(fault).Run();
    } else {
      Stop(owner);
    }
  }
}

GuestMicrophoneWatermark GuestMicrophoneHost::DrainAccounting(
    guest::Owner owner, GuestMicrophoneReader& ring) {
  if (ring.mapped() && !ring.invalid()) {
    if (const auto limit = ring.Snapshot()) {
      while (ring.received().packets < limit->packets) {
        if (!ring.Read({owner, ring.received().packets + 1}, *clock_, *limit)) {
          return ring.received();
        }
      }
      return *limit;  // Includes committed gaps with no following packet.
    }
  }
  return ring.received();
}

void GuestMicrophoneHost::Retire(guest::Owner owner, bool started,
                                 bool accounting_incomplete,
                                 MicrophoneIngressAccounting ingress,
                                 CaptureStopReason reason) {
  bool notify = false;
  if (auto found = streams_.find(owner.request);
      found != streams_.end() && found->second.owner == owner) {
    auto stream = streams_.extract(found);
    auto& ring = *stream.mapped().ring;
    const auto app = accounting_incomplete ? ring.received()
                                           : DrainAccounting(owner, ring);
    terminal_({owner, app.packets, app.gaps, ingress.dropped_packets,
               ingress.downstream_results_final, accounting_incomplete,
               ring.invalid()});
    notify = true;
  }
  if (auto found = consents_.find(owner.request);
      found != consents_.end() && found->second.owner == owner) {
    consents_.erase(found);
    notify = true;
  }
  if (!notify) return;
  std::string payload;
  if (PackCaptureControl(owner, {}, &payload)) {
    event_(kMicrophoneStop, std::move(payload));
  }
}

}  // namespace alloy::capture
