// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/browser_microphone_transport.h"

#include <map>
#include <optional>
#include <utility>

#include "base/check.h"
#include "base/functional/bind.h"
#include "base/memory/weak_ptr.h"
#include "brave/alloy/guest/capture/audio_packet_queue.h"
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
    AudioPacketQueue queue;
    // Tells the broker's front each slot the utility's reply frees.
    base::RepeatingClosure freed;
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
                size_t capacity,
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
                                       std::move(events.ended)),
              AudioPacketQueue(capacity), std::move(events.freed)});
    content::GetAudioService().RegisterAlloyInput(
        endpoint, channels, static_cast<uint32_t>(capacity),
        std::move(observer),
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
    const MicrophonePacketGap gap{packet.gap_duration, packet.gap_count};
    if (state.stage == Stage::kRegistering) {
      state.delivery.Drop(gap);
      return false;
    }
    if (!state.queue.Add(std::move(packet))) {
      // FULL: the stream's capacity is taken (v3 4.3); a gap, not an end.
      state.delivery.Drop(gap);
      return false;
    }
    SendNext(endpoint, state);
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

  void SetMuted(Endpoint endpoint, bool muted) override {
    DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
    if (endpoints_.contains(endpoint)) {
      // Ordered after Register on the same AudioService pipe.
      content::GetAudioService().SetAlloyInputMuted(endpoint, muted);
    }
  }

  void SetReference(Endpoint endpoint,
                    base::UnguessableToken reference) override {
    DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
    if (endpoints_.contains(endpoint)) {
      // Ordered after Register on the same AudioService pipe, as is the
      // reference's own registration.
      content::GetAudioService().SetAlloyInputReference(
          endpoint, reference.is_empty()
                        ? std::nullopt
                        : std::optional<base::UnguessableToken>(reference));
    }
  }

  size_t FreeSlots(Endpoint endpoint) const override {
    const auto found = endpoints_.find(endpoint);
    return found == endpoints_.end() ||
                   found->second.stage == Stage::kRegistering
               ? 0
               : found->second.queue.free();
  }

  MicrophoneIngressAccounting Accounting(Endpoint endpoint) const override {
    const auto found = endpoints_.find(endpoint);
    if (found == endpoints_.end()) return {};
    return SnapshotMicrophoneIngress(found->second.delivery,
                                     found->second.queue);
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

  // One packet in flight per endpoint; the reply sends the next.
  void SendNext(Endpoint endpoint, State& state) {
    if (state.stage != Stage::kReady) {
      return;
    }
    auto packet = state.queue.Send();
    if (!packet) {
      return;
    }
    state.stage = Stage::kSending;
    const auto gap =
        state.delivery.Begin({packet->gap_duration, packet->gap_count});
    content::GetAudioService().PushAlloyInput(
        endpoint, std::move(packet->planar_pcm), packet->first_sample,
        gap.duration, gap.count,
        mojo::WrapCallbackWithDropHandler(
            base::BindOnce(&AudioServiceMicrophoneTransport::OnPushed,
                           weak_factory_.GetWeakPtr(), endpoint),
            base::BindOnce(&AudioServiceMicrophoneTransport::OnPushDropped,
                           weak_factory_.GetWeakPtr(), endpoint)));
  }

  void End(Endpoint endpoint, MicrophoneRecordingEnd end) {
    const auto found = endpoints_.find(endpoint);
    if (found != endpoints_.end()) {
      auto& state = found->second;
      // Packets that never reached the utility are lost, and counted.
      for (const auto& packet : state.queue.TakeWaiting()) {
        state.delivery.Drop({packet.gap_duration, packet.gap_count});
      }
      state.delivery.End(end);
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
    state.queue.Sent();
    if (state.freed) {
      state.freed.Run();
    }
    if (result == IngressResult::ENDED) {
      // The live utility no longer has this endpoint: its stream closed.
      state.delivery.Finish(true);  // The outstanding result was observed.
      End(endpoint, MicrophoneRecordingEnd::kStreamClosed);
      return;
    }
    state.delivery.Finish(result == IngressResult::ACCEPTED);
    SendNext(endpoint, state);
  }

  // The AudioService pipe closed with this push outstanding.
  void OnPushDropped(Endpoint endpoint) {
    const auto found = endpoints_.find(endpoint);
    if (found != endpoints_.end()) {
      found->second.stage = Stage::kReady;
      found->second.queue.Sent();
      found->second.delivery.Finish(true);
      End(endpoint, MicrophoneRecordingEnd::kServiceLost);
    }
  }

  std::map<Endpoint, State> endpoints_;
  mojo::ReceiverSet<audio::mojom::AlloyInputRecordingObserver, Endpoint>
      observers_;
  base::WeakPtrFactory<AudioServiceMicrophoneTransport> weak_factory_{this};
};

// A playout reference's packets to the AudioService, at most
// kDefaultAudioCapacity of them awaiting the service's reply.
class AudioServicePlayoutReferenceTransport final
    : public PlayoutReferenceTransport {
 public:
  void Register(base::UnguessableToken reference, int channels) override {
    DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
    content::GetAudioService().RegisterAlloyPlayoutReference(reference,
                                                             channels);
  }

  void Push(base::UnguessableToken reference, MicrophonePacket packet) override {
    DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
    ++in_flight_;
    content::GetAudioService().PushAlloyPlayoutReference(
        reference, std::move(packet.planar_pcm), packet.first_sample,
        mojo::WrapCallbackWithDefaultInvokeIfNotRun(
            base::BindOnce(&AudioServicePlayoutReferenceTransport::OnPushed,
                           weak_factory_.GetWeakPtr()),
            false));
  }

  void Mark(base::UnguessableToken reference, bool restart) override {
    DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
    // Ordered with the packets on the same AudioService pipe.
    content::GetAudioService().MarkAlloyPlayoutReference(reference, restart);
  }

  size_t FreeSlots(base::UnguessableToken) const override {
    return in_flight_ < kDefaultAudioCapacity ? kDefaultAudioCapacity - in_flight_
                                              : 0;
  }

  void Revoke(base::UnguessableToken reference) override {
    DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
    content::GetAudioService().RevokeAlloyPlayoutReference(reference);
  }

  void ObserveFreed(base::RepeatingClosure freed) override {
    freed_ = std::move(freed);
  }

 private:
  void OnPushed(bool) {
    --in_flight_;
    if (freed_) {
      freed_.Run();
    }
  }

  size_t in_flight_ = 0;
  base::RepeatingClosure freed_;
  base::WeakPtrFactory<AudioServicePlayoutReferenceTransport> weak_factory_{
      this};
};

}  // namespace

std::unique_ptr<MicrophoneTransport> CreateBrowserMicrophoneTransport() {
  return std::make_unique<AudioServiceMicrophoneTransport>();
}

std::unique_ptr<PlayoutReferenceTransport>
CreateBrowserPlayoutReferenceTransport() {
  return std::make_unique<AudioServicePlayoutReferenceTransport>();
}

}  // namespace alloy::capture
