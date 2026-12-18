// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/native_audio_sources.h"

#include <algorithm>
#include <iterator>
#include <utility>
#include <vector>

#include "base/functional/bind.h"
#include "base/task/sequenced_task_runner.h"
#include "base/unguessable_token.h"
#include "media/base/audio_bus.h"
#include "media/base/channel_layout.h"

namespace alloy::capture {

NativeAudioSources::NativeAudioSources() {
  DETACH_FROM_SEQUENCE(sequence_checker_);
}

NativeAudioSources::~NativeAudioSources() = default;

bool NativeAudioSources::Register(const std::string& endpoint,
                                  int channels,
                                  size_t capacity,
                                  NativeAudioInput::RecordingEvents events) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!base::UnguessableToken::DeserializeFromString(endpoint) ||
      (channels != 1 && channels != 2) || !IsValidAudioCapacity(capacity)) {
    return false;
  }
  return sources_
      .try_emplace(endpoint,
                   Source{media::AudioParameters(
                       media::AudioParameters::AUDIO_PCM_LOW_LATENCY,
                       channels == 1 ? media::ChannelLayoutConfig::Mono()
                                     : media::ChannelLayoutConfig::Stereo(),
                         kMicrophoneSampleRate, kMicrophonePacketFrames),
                         capacity, std::move(events)})
      .second;
}

bool NativeAudioSources::HasSources() const {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  return !sources_.empty();
}

media::AudioParameters NativeAudioSources::Parameters(
    const std::string& endpoint) const {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto it = sources_.find(endpoint);
  return it == sources_.end() ? media::AudioParameters() : it->second.params;
}

media::AudioInputStream* NativeAudioSources::OpenStream(
    const std::string& endpoint,
    const media::AudioParameters& params,
    NativeAudioInput::Release release) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto it = sources_.find(endpoint);
  if (it == sources_.end() || it->second.stream) {
    return nullptr;
  }
  const auto& expected = it->second.params;
  if ((params.format() != media::AudioParameters::AUDIO_PCM_LOW_LATENCY &&
       params.format() != media::AudioParameters::AUDIO_PCM_LINEAR) ||
      params.channel_layout_config() != expected.channel_layout_config() ||
      params.sample_rate() != expected.sample_rate() ||
      params.frames_per_buffer() != expected.frames_per_buffer()) {
    return nullptr;
  }
  // The native AudioManager owns both the registry and its streams and closes
  // all streams before destruction.
  it->second.stream = new NativeAudioInput(
      expected.channels(), it->second.capacity,
      base::BindOnce(&NativeAudioSources::ReleaseStream, base::Unretained(this),
                      endpoint, std::move(release)),
      std::move(it->second.events));
  it->second.stream->SetMuted(it->second.muted);
  it->second.stream->SetBeforeCapture(
      base::BindRepeating(&NativeAudioSources::BeforeCapture,
                          weak_factory_.GetWeakPtr(), endpoint));
  return it->second.stream;
}

bool NativeAudioSources::SetMuted(const std::string& endpoint, bool muted) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto it = sources_.find(endpoint);
  if (it == sources_.end()) {
    return false;
  }
  it->second.muted = muted;
  if (it->second.stream) {
    it->second.stream->SetMuted(muted);
  }
  return true;
}

MicrophoneIngressResult NativeAudioSources::Push(
    const std::string& endpoint,
    base::span<const float> pcm,
    base::TimeTicks time,
    const media::AudioGlitchInfo& gap) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto it = sources_.find(endpoint);
  if (it == sources_.end() || !it->second.stream) {
    return MicrophoneIngressResult::kEnded;
  }
  return it->second.stream->PushPacket(pcm, time, gap);
}

void NativeAudioSources::Revoke(const std::string& endpoint) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto entry = sources_.extract(endpoint);
  if (!entry.empty() && entry.mapped().stream) {
    auto* stream = entry.mapped().stream.get();
    entry.mapped().stream = nullptr;
    stream->Revoke();
  }
  SchedulePruneChoice(endpoint);
}

bool NativeAudioSources::RegisterReference(const std::string& reference,
                                           int channels) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!base::UnguessableToken::DeserializeFromString(reference) ||
      (channels != 1 && channels != 2)) {
    return false;
  }
  return references_
      .try_emplace(reference,
                   Reference{channels,
                             std::make_unique<base::RepeatingCallbackList<
                                 void(const ReferenceEvent&)>>()})
      .second;
}

bool NativeAudioSources::PushReference(const std::string& reference,
                                       base::span<const float> pcm,
                                       base::TimeTicks audible) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto it = references_.find(reference);
  const size_t frames = kMicrophonePacketFrames;
  if (it == references_.end() || audible.is_null() ||
      pcm.size() != frames * it->second.channels) {
    return false;
  }
  auto bus = media::AudioBus::Create(it->second.channels, frames);
  for (int channel = 0; channel < it->second.channels; ++channel) {
    bus->channel(channel).copy_from(pcm.subspan(channel * frames, frames));
  }
  it->second.listeners->Notify(ReferenceEvent{bus.get(), audible});
  return true;
}

bool NativeAudioSources::MarkReference(const std::string& reference,
                                       bool restart) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto it = references_.find(reference);
  if (it == references_.end()) {
    return false;
  }
  it->second.listeners->Notify(ReferenceEvent{nullptr, {}, restart});
  return true;
}

void NativeAudioSources::RevokeReference(const std::string& reference) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!references_.erase(reference)) {
    return;
  }
  for (auto it = choices_.begin(); it != choices_.end();) {
    auto current = it++;
    if (current->second.reference == reference) {
      current->second.reference.clear();
      current->second.watchers->Notify(current->second.reference);
    }
  }
}

NativeAudioSources::InputChoice& NativeAudioSources::Choice(
    const std::string& endpoint) {
  auto [it, inserted] = choices_.try_emplace(endpoint);
  if (inserted) {
    it->second.watchers = std::make_unique<
        base::RepeatingCallbackList<void(const std::string&)>>();
    it->second.captures = std::make_unique<
        base::RepeatingCallbackList<void(base::TimeTicks)>>();
    auto prune = base::BindRepeating(&NativeAudioSources::SchedulePruneChoice,
                                     weak_factory_.GetWeakPtr(), endpoint);
    it->second.watchers->set_removal_callback(prune);
    it->second.captures->set_removal_callback(std::move(prune));
  }
  return it->second;
}

void NativeAudioSources::SchedulePruneChoice(const std::string& endpoint) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (sources_.contains(endpoint) || !choices_.contains(endpoint)) {
    return;
  }
  // Removing subscriptions can invoke this while either list is notifying.
  base::SequencedTaskRunner::GetCurrentDefault()->PostNonNestableTask(
      FROM_HERE, base::BindOnce(&NativeAudioSources::PruneChoice,
                                weak_factory_.GetWeakPtr(), endpoint));
}

void NativeAudioSources::PruneChoice(const std::string& endpoint) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (sources_.contains(endpoint)) {
    return;
  }
  if (const auto choice = choices_.find(endpoint);
      choice != choices_.end() && choice->second.watchers->empty() &&
      choice->second.captures->empty()) {
    choices_.erase(choice);
  }
}

bool NativeAudioSources::SetInputReference(const std::string& endpoint,
                                           const std::string& reference) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!sources_.contains(endpoint) ||
      (!reference.empty() && !references_.contains(reference))) {
    return false;
  }
  auto& choice = Choice(endpoint);
  if (choice.reference != reference) {
    choice.reference = reference;
    choice.watchers->Notify(choice.reference);
  }
  return true;
}

std::string NativeAudioSources::InputReference(
    const std::string& endpoint) const {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto it = choices_.find(endpoint);
  return it == choices_.end() ? std::string() : it->second.reference;
}

base::CallbackListSubscription NativeAudioSources::WatchInputReference(
    const std::string& endpoint,
    base::RepeatingCallback<void(const std::string&)> changed) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  return Choice(endpoint).watchers->Add(std::move(changed));
}

base::CallbackListSubscription NativeAudioSources::ListenToReference(
    const std::string& reference,
    ReferenceListener listener) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto it = references_.find(reference);
  if (it == references_.end()) {
    return base::CallbackListSubscription();
  }
  return it->second.listeners->Add(base::BindRepeating(
      [](const ReferenceListener& listener, const ReferenceEvent& event) {
        if (event.bus) {
          listener.packet.Run(*event.bus, event.audible);
        } else {
          listener.mark.Run(event.restart);
        }
      },
      std::move(listener)));
}

base::CallbackListSubscription NativeAudioSources::WatchCapture(
    const std::string& endpoint,
    base::RepeatingCallback<void(base::TimeTicks)> before) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  return Choice(endpoint).captures->Add(std::move(before));
}

void NativeAudioSources::BeforeCapture(const std::string& endpoint,
                                       base::TimeTicks capture) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (const auto it = choices_.find(endpoint); it != choices_.end()) {
    it->second.captures->Notify(capture);
  }
}

void NativeAudioSources::ReleaseStream(const std::string& endpoint,
                                       NativeAudioInput::Release release,
                                       media::AudioInputStream* stream) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto it = sources_.find(endpoint);
  if (it != sources_.end() && it->second.stream == stream) {
    it->second.stream = nullptr;
  }
  std::move(release).Run(stream);
}

base::TimeDelta EchoReferenceDelay(base::TimeTicks capture,
                                   base::TimeTicks audible) {
  return capture - audible;
}

EchoReferenceAligner::EchoReferenceAligner(size_t capacity)
    : capacity_(std::max<size_t>(capacity, 1)) {}
EchoReferenceAligner::~EchoReferenceAligner() = default;
EchoReferenceAligner::EchoReferenceAligner(EchoReferenceAligner&&) = default;
EchoReferenceAligner& EchoReferenceAligner::operator=(EchoReferenceAligner&&) =
    default;

bool EchoReferenceAligner::Add(std::unique_ptr<media::AudioBus> bus,
                               base::TimeTicks audible) {
  if (!last_capture_.is_null() && audible <= last_capture_) {
    // Its capture block already went: never paired with a later one.
    ++late_;
    return false;
  }
  if (std::exchange(discontinuity_, false)) {
    // A new timeline: what was waiting for the same or a later time is
    // superseded by it.
    superseded_ += std::erase_if(
        queue_, [audible](const Packet& p) { return p.audible >= audible; });
    queue_.push_back({std::move(bus), audible, true});
  } else {
    queue_.push_back({std::move(bus), audible, false});
  }
  if (queue_.size() > capacity_) {
    // Nothing is capturing: the oldest packet goes, and the next one waiting
    // follows a discontinuity.
    queue_.erase(queue_.begin());
    queue_.front().discontinuity = true;
    ++overflowed_;
  }
  return true;
}

void EchoReferenceAligner::Discontinuity() {
  discontinuity_ = true;
}

void EchoReferenceAligner::Restart() {
  cleared_ += queue_.size();
  queue_.clear();
  discontinuity_ = false;
  restart_ = true;
}

EchoReferenceAligner::Released EchoReferenceAligner::Release(
    base::TimeTicks capture) {
  Released released;
  released.restart = std::exchange(restart_, false);
  last_capture_ = capture;
  size_t due = 0;
  while (due < queue_.size() && queue_[due].audible <= capture) {
    queue_[due].delay = EchoReferenceDelay(capture, queue_[due].audible);
    ++due;
  }
  released.packets.assign(std::make_move_iterator(queue_.begin()),
                          std::make_move_iterator(queue_.begin() + due));
  queue_.erase(queue_.begin(), queue_.begin() + due);
  return released;
}

EchoReferenceSwitch::EchoReferenceSwitch(
    base::WeakPtr<NativeAudioSources> sources,
    std::string endpoint,
    Native native)
    : sources_(std::move(sources)),
      endpoint_(std::move(endpoint)),
      native_(std::move(native)),
      aligner_(kMaxAudioCapacity) {
  if (sources_) {
    watch_ = sources_->WatchInputReference(
        endpoint_, base::BindRepeating(&EchoReferenceSwitch::OnChanged,
                                       base::Unretained(this)));
  }
}

EchoReferenceSwitch::~EchoReferenceSwitch() {
  Stop();
}

bool EchoReferenceSwitch::Start(AppSink sink) {
  Stop();
  sink_ = std::move(sink);
  listening_ = true;
  Listen();
  return !app_reference_.empty() || native_started_;
}

void EchoReferenceSwitch::Stop() {
  if (listening_) {
    Unlisten();
    listening_ = false;
  }
}

void EchoReferenceSwitch::Listen() {
  const auto reference =
      sources_ ? sources_->InputReference(endpoint_) : std::string();
  if (!reference.empty()) {
    // A new pairing: the canceller's render stream changes source here.
    aligner_ = EchoReferenceAligner(kMaxAudioCapacity);
    aligner_.Discontinuity();
    app_listener_ = sources_->ListenToReference(
        reference,
        {base::BindRepeating(&EchoReferenceSwitch::OnPacket,
                             base::Unretained(this)),
         base::BindRepeating(&EchoReferenceSwitch::OnMark,
                             base::Unretained(this))});
    captures_ = sources_->WatchCapture(
        endpoint_, base::BindRepeating(&EchoReferenceSwitch::OnCapture,
                                       base::Unretained(this)));
    app_reference_ = reference;
    return;
  }
  native_started_ = native_.start && native_.start.Run();
}

void EchoReferenceSwitch::Unlisten() {
  if (!app_reference_.empty()) {
    app_listener_ = {};
    captures_ = {};
    app_reference_.clear();
  }
  if (native_started_) {
    native_started_ = false;
    native_.stop.Run();
  }
}

void EchoReferenceSwitch::OnChanged(const std::string& reference) {
  if (listening_ && reference != app_reference_) {
    Unlisten();
    Listen();
  }
}

void EchoReferenceSwitch::OnPacket(const media::AudioBus& bus,
                                   base::TimeTicks audible) {
  auto copy = media::AudioBus::Create(bus.channels(), bus.frames());
  bus.CopyTo(copy.get());
  aligner_.Add(std::move(copy), audible);
}

void EchoReferenceSwitch::OnMark(bool restart) {
  if (restart) {
    aligner_.Restart();
  } else {
    aligner_.Discontinuity();
  }
}

void EchoReferenceSwitch::OnCapture(base::TimeTicks capture) {
  auto released = aligner_.Release(capture);
  if (released.restart && sink_.discontinuity) {
    sink_.discontinuity.Run(true);
  }
  for (const auto& packet : released.packets) {
    if (packet.discontinuity && sink_.discontinuity) {
      sink_.discontinuity.Run(false);
    }
    if (sink_.data) {
      sink_.data.Run(*packet.bus, kMicrophoneSampleRate, packet.delay);
    }
  }
}

}  // namespace alloy::capture
