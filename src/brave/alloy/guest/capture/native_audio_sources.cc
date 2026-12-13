// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/native_audio_sources.h"

#include <utility>

#include "base/functional/bind.h"
#include "base/unguessable_token.h"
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
  const auto entry = sources_.extract(endpoint);
  if (!entry.empty() && entry.mapped().stream) {
    auto* stream = entry.mapped().stream.get();
    entry.mapped().stream = nullptr;
    stream->Revoke();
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

}  // namespace alloy::capture
