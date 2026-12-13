// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/native_audio_sources.h"

#include <algorithm>
#include <utility>

#include "base/functional/bind.h"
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
  if (const auto choice = choices_.find(endpoint);
      choice != choices_.end() && choice->second.watchers->empty()) {
    choices_.erase(choice);
  }
  const auto entry = sources_.extract(endpoint);
  if (!entry.empty() && entry.mapped().stream) {
    auto* stream = entry.mapped().stream.get();
    entry.mapped().stream = nullptr;
    stream->Revoke();
  }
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
                                 void(const media::AudioBus&, int,
                                      base::TimeDelta)>>()})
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
  // The echo canceller's delay: until the first sample is heard.
  it->second.listeners->Notify(*bus, kMicrophoneSampleRate,
                               std::max(audible - base::TimeTicks::Now(),
                                        base::TimeDelta()));
  return true;
}

void NativeAudioSources::RevokeReference(const std::string& reference) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!references_.erase(reference)) {
    return;
  }
  for (auto& [endpoint, choice] : choices_) {
    if (choice.reference == reference) {
      choice.reference.clear();
      choice.watchers->Notify(choice.reference);
    }
  }
}

NativeAudioSources::InputChoice& NativeAudioSources::Choice(
    const std::string& endpoint) {
  auto [it, inserted] = choices_.try_emplace(endpoint);
  if (inserted) {
    it->second.watchers = std::make_unique<
        base::RepeatingCallbackList<void(const std::string&)>>();
  }
  return it->second;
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
    PlayoutData data) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto it = references_.find(reference);
  return it == references_.end() ? base::CallbackListSubscription()
                                 : it->second.listeners->Add(std::move(data));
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

EchoReferenceSwitch::EchoReferenceSwitch(
    base::WeakPtr<NativeAudioSources> sources,
    std::string endpoint,
    Native native)
    : sources_(std::move(sources)),
      endpoint_(std::move(endpoint)),
      native_(std::move(native)) {
  if (sources_) {
    watch_ = sources_->WatchInputReference(
        endpoint_, base::BindRepeating(&EchoReferenceSwitch::OnChanged,
                                       base::Unretained(this)));
  }
}

EchoReferenceSwitch::~EchoReferenceSwitch() {
  Stop();
}

bool EchoReferenceSwitch::Start(NativeAudioSources::PlayoutData data) {
  Stop();
  data_ = std::move(data);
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
    app_listener_ = sources_->ListenToReference(reference, data_);
    app_reference_ = reference;
    return;
  }
  native_started_ = native_.start && native_.start.Run();
}

void EchoReferenceSwitch::Unlisten() {
  if (!app_reference_.empty()) {
    app_listener_ = {};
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

}  // namespace alloy::capture
