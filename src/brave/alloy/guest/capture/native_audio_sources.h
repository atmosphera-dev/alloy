// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_NATIVE_AUDIO_SOURCES_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_NATIVE_AUDIO_SOURCES_H_

#include <map>
#include <memory>
#include <string>

#include "base/callback_list.h"
#include "base/functional/callback.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/time/time.h"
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

  // The app's playout references (v3 section 5): what the app is about to
  // play, as an echo reference for its inputs. Packets are 10 ms, planar,
  // 48 kHz, with the time their first sample is heard.
  using PlayoutData = base::RepeatingCallback<
      void(const media::AudioBus& bus, int sample_rate, base::TimeDelta delay)>;
  bool RegisterReference(const std::string& reference, int channels);
  bool PushReference(const std::string& reference,
                     base::span<const float> pcm,
                     base::TimeTicks audible);
  // Inputs listening to a revoked reference fall back to the native one.
  void RevokeReference(const std::string& reference);
  // An input's echo reference: the app's |reference|, or empty for
  // Chromium's native render reference. Kept for a stream opened later.
  bool SetInputReference(const std::string& endpoint,
                         const std::string& reference);
  std::string InputReference(const std::string& endpoint) const;
  // |changed| runs whenever the input's reference changes.
  base::CallbackListSubscription WatchInputReference(
      const std::string& endpoint,
      base::RepeatingCallback<void(const std::string&)> changed);
  base::CallbackListSubscription ListenToReference(const std::string& reference,
                                                   PlayoutData data);
  base::WeakPtr<NativeAudioSources> GetWeakPtr() {
    return weak_factory_.GetWeakPtr();
  }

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

  struct Reference {
    int channels = 1;
    std::unique_ptr<base::RepeatingCallbackList<
        void(const media::AudioBus&, int, base::TimeDelta)>>
        listeners;
  };
  struct InputChoice {
    std::string reference;
    std::unique_ptr<base::RepeatingCallbackList<void(const std::string&)>>
        watchers;
  };
  InputChoice& Choice(const std::string& endpoint);

  std::map<std::string, Source> sources_;
  std::map<std::string, Reference> references_;
  std::map<std::string, InputChoice> choices_;
  SEQUENCE_CHECKER(sequence_checker_);
  base::WeakPtrFactory<NativeAudioSources> weak_factory_{this};
};

// Which echo reference one Alloy input's echo canceller listens to (v3
// section 5): Chromium's native render reference until the app sets a
// playout reference for the input, then the app's. It switches while
// listening, both ways. The audio service's reference provider for the
// input wraps it.
class MEDIA_EXPORT EchoReferenceSwitch {
 public:
  struct Native {
    // Starts the native reference; false if it couldn't.
    base::RepeatingCallback<bool()> start;
    base::RepeatingClosure stop;
  };

  EchoReferenceSwitch(base::WeakPtr<NativeAudioSources> sources,
                      std::string endpoint,
                      Native native);
  ~EchoReferenceSwitch();

  // Starts listening, with |data| for the app's reference. False if the
  // native reference was chosen and couldn't start.
  bool Start(NativeAudioSources::PlayoutData data);
  void Stop();
  // The app's reference ID being listened to, or empty.
  const std::string& app_reference() const { return app_reference_; }

 private:
  void Listen();
  void Unlisten();
  void OnChanged(const std::string& reference);

  const base::WeakPtr<NativeAudioSources> sources_;
  const std::string endpoint_;
  const Native native_;
  NativeAudioSources::PlayoutData data_;
  bool listening_ = false;
  bool native_started_ = false;
  std::string app_reference_;
  base::CallbackListSubscription watch_;
  base::CallbackListSubscription app_listener_;
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_NATIVE_AUDIO_SOURCES_H_
