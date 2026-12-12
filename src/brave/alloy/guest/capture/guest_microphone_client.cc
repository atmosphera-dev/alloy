// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_microphone_client.h"

#include <atomic>
#include <map>
#include <utility>

#include "base/functional/bind.h"
#include "brave/alloy/guest/capture/guest_microphone_control.h"
#include "brave/alloy/guest/capture/guest_microphone_ring.h"

namespace alloy::capture {
namespace {
using guest::Feature;
using guest::Owner;
using guest::ProviderResult;

class Client final : public guest::ExtensionSink,
                     public std::enable_shared_from_this<Client> {
 public:
  Client(guest::ExtensionEndpoint endpoint,
         scoped_refptr<base::SequencedTaskRunner> runner,
         std::shared_ptr<MicrophoneProvider> provider,
         std::function<void(bool)> ready)
      : endpoint_(std::move(endpoint)), runner_(std::move(runner)),
        provider_(std::move(provider)), ready_(std::move(ready)) {}

  bool Bind(std::string catalog) {
    if (!endpoint_.attach(Feature::kCapture, shared_from_this())) {
      return false;
    }
    const uint64_t sent = guest::media::AppTimeUs();
    if (!endpoint_.call(Feature::kMedia, "clock", {},
        [weak = weak_from_this(), sent, catalog = std::move(catalog)](
            ProviderResult result, uint64_t guest_send, std::string text) mutable {
          const uint64_t received = guest::media::AppTimeUs();
          if (auto self = weak.lock()) {
            self->Post(&Client::OnClock, result, sent, guest_send, received,
                       std::move(text), std::move(catalog));
          }
        })) {
      Retire();
      return false;
    }
    return true;
  }

  void Event(Owner, std::string operation, std::string payload) override {
    Post(&Client::OnEvent, std::move(operation), std::move(payload));
  }
  void Resource(guest::stream::Resource) override {}
  void OwnerChanged(Owner) override {}  // Picture generations don't own capture.
  void ViewRetired(uint64_t) override { Retire(); }
  void Retire() override {
    if (!retired_.exchange(true)) {
      Post(&Client::OnRetired);
    }
  }
  void Wait() override {}  // The app sequence may be closing this view itself.

 private:
  struct Stream {
    Owner owner;
    std::string device;
    std::unique_ptr<GuestMicrophoneRing> ring;
    bool started = false;
  };

  template <typename Method, typename... Args>
  void Post(Method method, Args&&... args) {
    runner_->PostTask(FROM_HERE, base::BindOnce(
        [](std::shared_ptr<Client> self, Method invoke, std::decay_t<Args>... stored) {
          ((*self).*invoke)(std::move(stored)...);
        }, shared_from_this(), method, std::forward<Args>(args)...));
  }

  void OnClock(ProviderResult result, uint64_t sent, uint64_t guest_send,
               uint64_t received, std::string text, std::string catalog) {
    if (retired_) {
      return;
    }
    uint64_t guest_receive;
    if (result == ProviderResult::kOk && guest::ParseUnsigned(text, &guest_receive)) {
      clock_ = mapping_.Observe(sent, guest_receive, guest_send, received);
    }
    if (!clock_ || !endpoint_.call(Feature::kCapture, kMicrophoneCatalog,
        std::move(catalog), [weak = weak_from_this()](ProviderResult status,
                                                      uint64_t, std::string) {
          if (auto self = weak.lock()) {
            self->Post(&Client::Ready, status == ProviderResult::kOk);
          }
        })) {
      Ready(false);
    }
  }

  void Ready(bool ok) {
    auto ready = std::move(ready_);
    if (ready) {
      ready(ok && !retired_);
    }
  }

  void OnEvent(std::string operation, std::string payload) {
    if (retired_ || !clock_) {
      return;
    }
    const bool consent = operation == kMicrophoneConsent;
    const bool start = operation == kMicrophoneStart;
    if (!consent && !start && operation != kMicrophoneStop) {
      return;
    }
    std::vector<std::string> fields;
    const auto owner = UnpackMicrophoneControl(payload, consent || start ? 2 : 0,
                                              &fields);
    if (!owner) {
      return;
    }
    if (consent) {
      RequestConsent(*owner, std::move(fields[4]), std::move(fields[5]));
    } else if (start) {
      int channels;
      if (base::StringToInt(fields[5], &channels)) {
        Setup(*owner, std::move(fields[4]), channels);
      }
    } else {
      Stop(*owner);
    }
  }

  void RequestConsent(Owner owner, std::string origin, std::string device) {
    if (!consents_.try_emplace(owner.request, owner).second) {
      return;
    }
    provider_->RequestConsent(owner, std::move(origin), std::move(device),
        base::BindOnce([](std::weak_ptr<Client> weak, Owner original, bool allowed) {
          if (auto self = weak.lock()) {
            self->SendConsent(original, allowed);
          }
        }, weak_from_this(), owner));
  }

  void SendConsent(Owner owner, bool allowed) {
    const auto found = consents_.find(owner.request);
    if (retired_ || found == consents_.end() || found->second != owner) {
      return;
    }
    consents_.erase(found);
    std::string payload;
    if (PackMicrophoneControl(owner, {allowed ? "1" : "0"}, &payload)) {
      endpoint_.call(Feature::kCapture, kMicrophoneConsent, std::move(payload), {});
    }
  }

  void Setup(Owner owner, std::string device, int channels) {
    if (streams_.contains(owner.request)) {
      return;
    }
    std::string payload;
    auto ring = std::make_unique<GuestMicrophoneRing>(owner, *clock_);
    if (!PackMicrophoneControl(owner, {}, &payload) || !ring->Configure(channels)) {
      return;
    }
    auto fd = ring->DuplicateRing();
    streams_.emplace(owner.request, Stream{owner, std::move(device), std::move(ring)});
    if (!endpoint_.microphone_ring(std::move(payload), std::move(fd),
        [weak = weak_from_this(), owner](ProviderResult status, uint64_t, std::string) {
          if (auto self = weak.lock()) {
            self->Post(&Client::OnMapped, owner, status == ProviderResult::kOk);
          }
        })) {
      Stop(owner);
    }
  }

  void OnMapped(Owner owner, bool ok) {
    auto* stream = Find(owner);
    if (retired_ || !stream || stream->started) {
      return;
    }
    if (!ok) {
      Stop(owner);
      return;
    }
    stream->started = true;
    provider_->Start(owner, stream->device,
        base::BindRepeating([](std::weak_ptr<Client> weak, Owner original,
                               MicrophonePacket packet) {
          auto self = weak.lock();
          return self && self->SendSamples(original, std::move(packet));
        }, weak_from_this(), owner));
  }

  bool SendSamples(Owner owner, MicrophonePacket packet) {
    auto* stream = Find(owner);
    if (retired_ || !stream || !stream->started) {
      return false;
    }
    auto credit = stream->ring->Write(std::move(packet));
    std::string payload;
    return credit && PackGuestMicrophoneCredit(*credit, &payload) &&
        endpoint_.call(Feature::kCapture, kMicrophonePacket, std::move(payload),
          [weak = weak_from_this(), expected = *credit](ProviderResult result,
                                                         uint64_t, std::string response) {
            if (auto self = weak.lock()) {
              self->Post(&Client::Release, expected, result, std::move(response));
            }
          });
  }

  void Release(GuestMicrophoneCredit expected, ProviderResult result,
               std::string response) {
    auto* stream = Find(expected.owner);
    const auto returned = UnpackGuestMicrophoneCredit(response);
    if (stream && result == ProviderResult::kOk && returned &&
        returned->owner == expected.owner && returned->index == expected.index) {
      stream->ring->Release(*returned);
    }
  }

  Stream* Find(Owner owner) {
    const auto found = streams_.find(owner.request);
    return found != streams_.end() && found->second.owner == owner
               ? &found->second : nullptr;
  }

  void Stop(Owner owner) {
    if (const auto consent = consents_.find(owner.request);
        consent != consents_.end() && consent->second == owner) {
      consents_.erase(consent);
    }
    if (auto* stream = Find(owner)) {
      const bool started = stream->started;
      streams_.erase(owner.request);
      if (started) {
        provider_->Stop(owner);
      }
    }
  }

  void OnRetired() {
    consents_.clear();
    while (!streams_.empty()) {
      Stop(streams_.begin()->second.owner);
    }
    Ready(false);
  }

  const guest::ExtensionEndpoint endpoint_;
  const scoped_refptr<base::SequencedTaskRunner> runner_;
  const std::shared_ptr<MicrophoneProvider> provider_;
  std::function<void(bool)> ready_;
  std::atomic<bool> retired_{false};
  guest::media::ClockMapping mapping_;
  std::optional<guest::media::ClockSample> clock_;
  std::map<uint64_t, Owner> consents_;
  std::map<uint64_t, Stream> streams_;
};

}  // namespace

bool BindGuestMicrophone(guest::ExtensionEndpoint endpoint,
                         scoped_refptr<base::SequencedTaskRunner> runner,
                         std::shared_ptr<MicrophoneProvider> provider,
                         std::vector<MicrophoneDevice> catalog,
                         std::function<void(bool)> ready) {
  if (!runner || !provider || !endpoint.attach || !endpoint.call ||
      !endpoint.microphone_ring) {
    return false;
  }
  std::vector<std::string> fields;
  for (auto& device : catalog) {
    fields.push_back(std::move(device.id));
    fields.push_back(std::move(device.label));
    fields.push_back(std::to_string(device.channels));
  }
  std::string list;
  std::string payload;
  return guest::PackFields(fields, &list) &&
         guest::PackFields({std::to_string(catalog.size()), std::move(list)}, &payload) &&
         std::make_shared<Client>(std::move(endpoint), std::move(runner),
                                  std::move(provider), std::move(ready))->Bind(std::move(payload));
}

}  // namespace alloy::capture
