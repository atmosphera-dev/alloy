// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_NATIVE_AUDIO_SOURCES_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_NATIVE_AUDIO_SOURCES_H_

#include <map>
#include <string>

#include "base/memory/raw_ptr.h"
#include "brave/alloy/guest/capture/native_audio_input.h"
#include "media/base/audio_parameters.h"
#include "media/base/media_export.h"

namespace alloy::capture {

// Private audio utility endpoints. IDs describe individual authorized capture
// generations, never catalog entries or renderer-visible device IDs.
class MEDIA_EXPORT NativeAudioSources {
 public:
  NativeAudioSources();
  ~NativeAudioSources();

  bool Register(const std::string& endpoint,
                int channels,
                size_t capacity,
                NativeAudioInput::RecordingEvents events = {});
  bool HasSources() const;
  media::AudioParameters Parameters(const std::string& endpoint) const;
  media::AudioInputStream* OpenStream(const std::string& endpoint,
                                      const media::AudioParameters& params,
                                      NativeAudioInput::Release release);
  MicrophoneIngressResult Push(const std::string& endpoint,
                              base::span<const float> pcm,
                              base::TimeTicks time,
                              const media::AudioGlitchInfo& gap);
  void Revoke(const std::string& endpoint);
  // The app's mute for a registered endpoint, kept for a stream opened later.
  bool SetMuted(const std::string& endpoint, bool muted);

 private:
  struct Source {
    media::AudioParameters params;
    size_t capacity;
    NativeAudioInput::RecordingEvents events;
    raw_ptr<NativeAudioInput> stream = nullptr;
    bool muted = false;
  };

  void ReleaseStream(const std::string& endpoint,
                     NativeAudioInput::Release release,
                     media::AudioInputStream* stream);

  std::map<std::string, Source> sources_;
  SEQUENCE_CHECKER(sequence_checker_);
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_NATIVE_AUDIO_SOURCES_H_
