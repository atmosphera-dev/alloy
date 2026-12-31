// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/media_host.h"
#include <atomic>
#include <limits>
#include <utility>
#include <vector>
#include "base/functional/bind.h"
#include "base/task/single_thread_task_runner.h"
#include "brave/alloy/guest/media/pcm_ring.h"
#include "brave/alloy/guest/media/reference_time_bridge.h"
#include "media/base/audio_parameters.h"
#include "media/base/channel_layout.h"
namespace alloy::guest::media {
class Host::State : public std::enable_shared_from_this<State> {
 public:
  State(Owner owner, std::shared_ptr<const SessionClock> clock,
        stream::StreamEvent event, stream::SendResource resource,
        std::function<void(bool)> capture_ready)
      : clock_(std::move(clock)), event_(std::move(event)), resource_(std::move(resource)),
        capture_ready_(std::move(capture_ready)),
        runner_(base::SingleThreadTaskRunner::GetCurrentDefault()) {
    OwnerChanged(owner, true);
  }
  struct Epoch { Owner owner; bool ready; uint64_t admitted; };
  std::optional<Epoch> ReadEpoch() const {
    // All fields are SC atomics, so there is no data race or torn native owner.
    // Try once: a callback racing UI publication drops explicitly, never spins
    // or waits for that sequence. The fixed ring lives as long as this state.
    const auto version = epoch_version_.load();
    if (version & 1) return std::nullopt;
    Epoch value{{epoch_view_.load(), epoch_document_.load(), epoch_request_.load(),
                  epoch_generation_.load()}, epoch_ready_.load(), epoch_admitted_.load()};
    if (epoch_version_.load() != version) return std::nullopt;
    return value;
  }
  void OwnerChanged(Owner owner, bool ready) {
    if (retired_) return;
    if (epoch_version_.load() > std::numeric_limits<uint64_t>::max() - 2) { Retire(); return; }
    epoch_version_.fetch_add(1);
    epoch_view_.store(owner.view); epoch_document_.store(owner.document);
    epoch_request_.store(owner.request); epoch_generation_.store(owner.generation);
    epoch_ready_.store(ready); epoch_admitted_.store(clock_->Now());
    epoch_version_.fetch_add(1);
    if (ring_.load()) capture_ready_(true);
  }
  void Retire() {
    retired_.store(true);
    if (auto ring = ring_.load()) ring->Retire();
  }
  bool Parameters(CefAudioParameters& params) {
    const auto epoch = ReadEpoch();
    if (retired_ || !ring_.load() || !epoch || !epoch->ready) return false;
    params = params_;
    return true;
  }
  void Started(const CefAudioParameters& params, int channels) {
    // GetAudioParameters is admitted on UI before starting the native stream;
    // configured params and all mappings are immutable after publication.
    format_ok_ = params.sample_rate == params_.sample_rate &&
        params.channel_layout == params_.channel_layout &&
        params.frames_per_buffer == params_.frames_per_buffer && channels == channels_;
    restart_ = true;
    last_reference_ = {};
    Status(format_ok_ ? 1 : 3);
  }
  void Packet(const float** data, int frames) {
    auto ring = ring_.load();
    const auto epoch = ReadEpoch();
    if (retired_ || !ring || frames <= 0) return;
    if (!epoch) { ring->Gap(frames); Status(4); return; }
    const auto* source = ScopedSourceReference::Audio();
    if (!format_ok_ || !epoch->ready || !source) {
      ring->Gap(frames);
      Status(!source || !format_ok_ ? 3 : 4);
      return;
    }
    auto reference = clock_->Map(source->reference);
    if (!reference || *reference < epoch->admitted) { ring->Gap(frames); Status(3); return; }
    // TimeTicks should not go backwards. Source restart/native glitches reset
    // the source sample epoch without ever resetting the session's origin.
    const bool restart = restart_.exchange(false) ||
        (!last_reference_.is_null() && source->reference < last_reference_);
    last_reference_ = source->reference;
    if (!ring->Capture(epoch->owner, data, frames, *reference, source->source_us,
                         source->gap_us, restart)) Status(4);
    Wake();
  }
  void Stopped() { restart_ = true; Status(2); }
  void Error() { restart_ = true; Status(3); }
  void Call(Owner owner, const std::string& operation, const std::string& payload,
             ProviderReply reply) {
    const auto epoch = ReadEpoch();
    if (retired_ || !epoch || owner != epoch->owner) {
      reply(ProviderResult::kCancelled, {}); return;
    }
    if (operation == "clock") {
      reply(ProviderResult::kOk, std::to_string(clock_->Now())); return;
    }
    std::vector<std::string> fields;
    uint64_t n[6] = {};
    if (operation == "stop") {
      Stop();
      reply(ProviderResult::kOk, std::to_string(last_.dropped_frames)); return;
    }
    if (operation != "start") { reply(ProviderResult::kUnavailable, {}); return; }
    if (ring_.load() || !UnpackFields(payload, 6, &fields)) {
      reply(ProviderResult::kFailed, {}); return;
    }
    for (size_t i = 0; i < 6; ++i)
      if (!ParseUnsigned(fields[i], &n[i])) { reply(ProviderResult::kFailed, {}); return; }
    if (n[0] > std::numeric_limits<int>::max() || n[1] > ::media::CHANNEL_LAYOUT_MAX ||
        n[2] > std::numeric_limits<int>::max() || n[3] > std::numeric_limits<uint32_t>::max() ||
        n[5] > kPcmMaxCapture) {
      reply(ProviderResult::kFailed, {}); return;
    }
    const auto layout = static_cast<::media::ChannelLayout>(n[1]);
    const int channels = ::media::ChannelLayoutToChannelCount(layout);
    if (channels <= 0) { reply(ProviderResult::kFailed, {}); return; }
    ::media::AudioParameters native(::media::AudioParameters::AUDIO_PCM_LINEAR,
        ::media::ChannelLayoutConfig(layout, channels), n[0], n[2]);
    auto ring = std::make_unique<PcmRing>();
    if (!native.IsValid() || !ring->Configure(n[3], n[4], n[0], n[1], channels, n[2])) {
      reply(ProviderResult::kFailed, {}); return;
    }
    params_.sample_rate = n[0];
    params_.channel_layout = static_cast<cef_channel_layout_t>(n[1]);
    params_.frames_per_buffer = n[2];
    channels_ = channels;
    capture_ = n[5];
    ring->Continue(capture_, last_);
    owned_ring_ = std::move(ring);
    ring_.store(owned_ring_.get());
    Event(owner, "configured", 0);
    capture_ready_(false);  // Includes late attachment to an already audible source.
    reply(ProviderResult::kOk, {});
  }
  void Release(Owner owner, const std::string& payload, ProviderReply reply) {
    uint64_t token = 0;
    auto ring = ring_.load();
    bool ok = ParseUnsigned(payload, &token) && ring && ring->Release(owner, token);
    for (auto old = held_rings_.begin(); !ok && old != held_rings_.end(); ++old) {
      if (!(ok = (*old)->Release(owner, token))) continue;
      if (!(*old)->Leased()) held_rings_.erase(old);
      break;
    }
    reply(ok ? ProviderResult::kOk : ProviderResult::kFailed, {});
  }
 private:
  // Ends the capture of the page's sound. The page plays on.
  void Stop() {
    if (!ring_.exchange(nullptr)) return;
    // Parameters() refuses from here on. The reset ends the native stream and its
    // thread before it returns, so nobody uses the ring after that.
    capture_ready_(true);
    owned_ring_->Retire();
    last_ = owned_ring_->position();
    // The app reads its packets as long as it likes. Their memory goes with the last.
    if (owned_ring_->Leased()) held_rings_.push_back(std::move(owned_ring_));
    owned_ring_.reset();
    status_.store(0);
  }
  void Status(unsigned code) { if (!retired_) { status_.store(code); Wake(); } }
  void Wake() {
    if (retired_ || wake_.exchange(true)) return;
    std::weak_ptr<State> weak = weak_from_this();
    runner_->PostTask(FROM_HERE, base::BindOnce([](std::weak_ptr<State> weak) {
      if (auto self = weak.lock()) self->Pump();
    }, std::move(weak)));
  }
  void Event(Owner owner, std::string state, uint64_t dropped) {
    std::string payload;
    PackFields({std::move(state), std::to_string(dropped), std::to_string(capture_)}, &payload);
    event_(owner, "state", std::move(payload));
  }
  void Pump() {
    wake_.store(false);
    if (retired_) return;
    auto ring = ring_.load();
    auto epoch = ReadEpoch();
    if (!ring || !epoch) return;
    const unsigned status = status_.exchange(0);
    if (status) {
      const char* names[] = {"", "started", "stopped", "error", "gap"};
      Event(epoch->owner, names[status], ring->dropped_frames());
    }
    if (auto packet = ring->Take()) {
      if (packet->owner != epoch->owner || !epoch->ready) {
        ring->Gap(packet->frames);
        ring->Release(packet->owner, packet->token);
      } else {
        std::string description, packed;
        PackPcm(*packet, &description);
        PackExtension({Feature::kMedia, packet->token, "pcm", description}, &packed);
        if (resource_({Message::kExtensionResource, {}, 0, packet->owner, packed},
                         {ring->Handle(packet->token)})) {
          event_(packet->owner, "pcm", std::move(description));
        } else {
          ring->Gap(packet->frames);
          ring->Release(packet->owner, packet->token);
          Event(epoch->owner, "gap", ring->dropped_frames());
        }
      }
    }
    if (ring->Ready() || status_.load()) Wake();
  }
  const std::shared_ptr<const SessionClock> clock_;
  const stream::StreamEvent event_;
  const stream::SendResource resource_;
  const std::function<void(bool)> capture_ready_;
  const scoped_refptr<base::SingleThreadTaskRunner> runner_;
  static_assert(std::atomic<uint64_t>::is_always_lock_free);
  std::atomic<uint64_t> epoch_version_{0}, epoch_view_{0}, epoch_document_{0};
  std::atomic<uint64_t> epoch_request_{0}, epoch_generation_{0}, epoch_admitted_{0};
  std::atomic<bool> epoch_ready_{false};
  std::unique_ptr<PcmRing> owned_ring_;
  std::atomic<PcmRing*> ring_{nullptr};
  // UI sequence only: earlier captures of which the app still holds packets.
  std::vector<std::unique_ptr<PcmRing>> held_rings_;
  PcmPosition last_;
  uint64_t capture_ = 0;
  std::atomic<bool> retired_{false}, wake_{false};
  std::atomic<unsigned> status_{0};
  CefAudioParameters params_;
  int channels_ = 0;
  // Capture-thread state. Stop() joins the previous CEF source before restart.
  bool format_ok_ = false;
  std::atomic<bool> restart_{true};
  base::TimeTicks last_reference_;
};
Host::Host(Owner owner, std::shared_ptr<const SessionClock> clock,
           stream::StreamEvent event, stream::SendResource resource,
           std::function<void(bool)> ready)
    : state_(std::make_shared<State>(owner, std::move(clock), std::move(event),
                                      std::move(resource), std::move(ready))) {}
Host::~Host() { Retire(); }
void Host::OwnerChanged(Owner owner, bool ready) { state_->OwnerChanged(owner, ready); }
void Host::Retire() { state_->Retire(); }
bool Host::Parameters(CefAudioParameters& params) { return state_->Parameters(params); }
void Host::Started(const CefAudioParameters& params, int channels) { state_->Started(params, channels); }
void Host::Packet(const float** channels, int frames) { state_->Packet(channels, frames); }
void Host::Stopped() { state_->Stopped(); }
void Host::Error() { state_->Error(); }
void Host::Call(Owner owner, const std::string& operation, const std::string& payload,
                 ProviderReply reply) { state_->Call(owner, operation, payload, std::move(reply)); }
void Host::Release(Owner owner, const std::string& payload, ProviderReply reply) {
  state_->Release(owner, payload, std::move(reply));
}
}  // namespace alloy::guest::media
