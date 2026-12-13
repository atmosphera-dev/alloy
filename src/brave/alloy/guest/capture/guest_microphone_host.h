// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_HOST_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_HOST_H_

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>

#include "brave/alloy/guest/capture/guest_microphone_ring.h"
#include "brave/alloy/guest/providers.h"

namespace alloy::capture {

// Only the native view binds this adapter. Outer extension authority is
// checked by the session; inner capture authority comes from the broker.
class GuestMicrophoneHost final : public MicrophoneProvider {
 public:
  using Event = std::function<bool(std::string, std::string)>;
  GuestMicrophoneHost(std::shared_ptr<const guest::media::SessionClock> clock,
                      Event event,
                      guest::ViewReferee::CaptureTerminalSink terminal);
  ~GuestMicrophoneHost() override;

  bool SetCatalog(MicrophoneBroker& broker, MicrophoneBroker::Binding binding,
                  const std::string& payload);
  bool Consent(const std::string& payload);
  bool MapRing(const std::string& payload, const base::ScopedFD& fd);
  bool Samples(const std::string& payload, std::string* receipt);

  void RequestConsent(guest::Owner owner, std::string origin,
                      std::string device,
                      base::OnceCallback<void(bool)> reply) override;
  void Start(guest::Owner owner, std::string device,
             MicrophoneSamples samples) override;
  void Stop(guest::Owner owner) override;
  void StartWithFaultHandler(guest::Owner owner, std::string device,
                             MicrophoneSamples samples,
                             base::OnceClosure fault) override;
  void Retire(guest::Owner owner, bool started, bool accounting_incomplete,
              MicrophoneIngressAccounting ingress,
              CaptureStopReason reason) override;

 private:
  struct ConsentRequest {
    guest::Owner owner;
    base::OnceCallback<void(bool)> reply;
  };
  struct Stream {
    guest::Owner owner;
    std::unique_ptr<GuestMicrophoneReader> ring;
    MicrophoneSamples samples;
    base::OnceClosure fault;
  };
  GuestMicrophoneWatermark DrainAccounting(guest::Owner owner,
                                          GuestMicrophoneReader& ring);
  void Fault(guest::Owner owner);
  const std::shared_ptr<const guest::media::SessionClock> clock_;
  const Event event_;
  const guest::ViewReferee::CaptureTerminalSink terminal_;
  std::map<std::string, int> channels_;
  std::map<uint64_t, ConsentRequest> consents_;
  std::map<uint64_t, Stream> streams_;
};

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_HOST_H_
