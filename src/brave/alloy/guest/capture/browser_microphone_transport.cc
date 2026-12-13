// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/browser_microphone_transport.h"

#include <map>
#include <utility>

#include "base/check.h"
#include "base/functional/bind.h"
#include "base/memory/weak_ptr.h"
#include "brave/alloy/guest/capture/microphone_broker.h"
#include "brave/alloy/guest/capture/microphone_packet_delivery.h"
#include "brave/alloy/guest/capture/native_audio_input.h"
#include "content/public/browser/audio_service.h"
#include "content/public/browser/browser_thread.h"
#include "mojo/public/cpp/bindings/callback_helpers.h"
#include "mojo/public/cpp/bindings/receiver_set.h"
#include "services/audio/public/mojom/audio_service.mojom.h"

namespace alloy::capture {
namespace {

using IngressResult = audio::mojom::AlloyInputIngressResult;

class AudioServiceMicrophoneTransport final
    : public MicrophoneTransport,
      public audio::mojom::AlloyInputRecordingObserver {
  using Endpoint = MicrophoneBroker::Endpoint;
  enum class Stage { kRegistering, kReady, kSending };
  struct State {
    Stage stage;
    mojo::ReceiverId observer;
    base::OnceClosure started;
    MicrophonePacketDelivery delivery;
  };

 public:
  AudioServiceMicrophoneTransport() {
    // The utility drops this observer only after reporting the end, so a
    // disconnect without that report means the AudioService was lost.
    observers_.set_disconnect_handler(base::BindRepeating(
        &AudioServiceMicrophoneTransport::OnServiceLost,
        base::Unretained(this)));
  }
  ~AudioServiceMicrophoneTransport() override { DCHECK(endpoints_.empty()); }

  void Register(Endpoint endpoint,
                int channels,
                RecordingEvents events,
                base::OnceCallback<void(bool)> reply) override {
    DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
    if (endpoints_.contains(endpoint)) {
      std::move(reply).Run(false);
      return;
    }
    mojo::PendingRemote<audio::mojom::AlloyInputRecordingObserver> observer;
    const auto receiver =
        observers_.Add(this, observer.InitWithNewPipeAndPassReceiver(), endpoint);
    endpoints_.emplace(
        endpoint,
        State{Stage::kRegistering, receiver, std::move(events.started),
              MicrophonePacketDelivery(base::Seconds(1) *
                                           kMicrophonePacketFrames /
                                           kMicrophoneSampleRate,
                                       std::move(events.ended))});
    content::GetAudioService().RegisterAlloyInput(
        endpoint, channels, std::move(observer),
        mojo::WrapCallbackWithDefaultInvokeIfNotRun(
            base::BindOnce(&AudioServiceMicrophoneTransport::OnRegistered,
                           weak_factory_.GetWeakPtr(), endpoint,
                           std::move(reply)),
            false));
  }

  bool Push(Endpoint endpoint, MicrophonePacket packet) override {
    DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
    const auto found = endpoints_.find(endpoint);
    if (found == endpoints_.end()) {
      return false;
    }
    auto& state = found->second;
    MicrophonePacketGap gap{packet.gap_duration, packet.gap_count};
    if (state.stage != Stage::kReady) {
      state.delivery.Drop(gap);
      return false;
    }
    state.stage = Stage::kSending;
    gap = state.delivery.Begin(gap);
    content::GetAudioService().PushAlloyInput(
        endpoint, std::move(packet.planar_pcm), packet.first_sample,
        gap.duration, gap.count,
        mojo::WrapCallbackWithDropHandler(
            base::BindOnce(&AudioServiceMicrophoneTransport::OnPushed,
                           weak_factory_.GetWeakPtr(), endpoint),
            base::BindOnce(&AudioServiceMicrophoneTransport::OnPushDropped,
                           weak_factory_.GetWeakPtr(), endpoint)));
    // Accepted for sending, not a synchronous delivery acknowledgement.
    return true;
  }

  void Revoke(Endpoint endpoint) override {
    DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
    const auto state = endpoints_.extract(endpoint);
    if (!state.empty()) {
      observers_.Remove(state.mapped().observer);
      // Register and revoke use the same browser AudioService pipe. If
      // Register is still in flight, revoke follows it on that pipe.
      content::GetAudioService().RevokeAlloyInput(endpoint);
    }
  }

  MicrophoneIngressAccounting Accounting(Endpoint endpoint) const override {
    const auto found = endpoints_.find(endpoint);
    if (found == endpoints_.end()) return {};
    return found->second.delivery.Accounting();
  }

 private:
  void OnRecordingStarted() override {
    const auto found = endpoints_.find(observers_.current_context());
    if (found != endpoints_.end() && found->second.started) {
      auto started = std::move(found->second.started);
      std::move(started).Run();
    }
  }

  void OnRecordingEnded() override {
    End(observers_.current_context(), MicrophoneRecordingEnd::kStreamClosed);
  }

  void OnServiceLost() {
    End(observers_.current_context(), MicrophoneRecordingEnd::kServiceLost);
  }

  void End(Endpoint endpoint, MicrophoneRecordingEnd end) {
    const auto found = endpoints_.find(endpoint);
    if (found != endpoints_.end()) {
      found->second.delivery.End(end);
    }
  }

  void OnRegistered(Endpoint endpoint,
                    base::OnceCallback<void(bool)> reply,
                    bool registered) {
    const auto found = endpoints_.find(endpoint);
    if (found == endpoints_.end()) {
      std::move(reply).Run(false);
      return;
    }
    if (registered) {
      found->second.stage = Stage::kReady;
    } else {
      observers_.Remove(found->second.observer);
      endpoints_.erase(found);
    }
    std::move(reply).Run(registered);
  }

  void OnPushed(Endpoint endpoint, IngressResult result) {
    const auto found = endpoints_.find(endpoint);
    if (found == endpoints_.end()) {
      return;
    }
    auto& state = found->second;
    state.stage = Stage::kReady;
    if (result == IngressResult::ENDED) {
      // The live utility no longer has this endpoint: its stream closed.
      state.delivery.Finish(true);  // The outstanding result was observed.
      End(endpoint, MicrophoneRecordingEnd::kStreamClosed);
      return;
    }
    state.delivery.Finish(result == IngressResult::ACCEPTED);
  }

  // The AudioService pipe closed with this push outstanding.
  void OnPushDropped(Endpoint endpoint) {
    const auto found = endpoints_.find(endpoint);
    if (found != endpoints_.end()) {
      found->second.stage = Stage::kReady;
      found->second.delivery.Finish(true);
      End(endpoint, MicrophoneRecordingEnd::kServiceLost);
    }
  }

  std::map<Endpoint, State> endpoints_;
  mojo::ReceiverSet<audio::mojom::AlloyInputRecordingObserver, Endpoint>
      observers_;
  base::WeakPtrFactory<AudioServiceMicrophoneTransport> weak_factory_{this};
};

}  // namespace

std::unique_ptr<MicrophoneTransport> CreateBrowserMicrophoneTransport() {
  return std::make_unique<AudioServiceMicrophoneTransport>();
}

}  // namespace alloy::capture
