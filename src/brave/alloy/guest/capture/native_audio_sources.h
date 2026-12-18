// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_NATIVE_AUDIO_SOURCES_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_NATIVE_AUDIO_SOURCES_H_

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "base/callback_list.h"
#include "base/functional/callback.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/time/time.h"
#include "brave/alloy/guest/capture/native_audio_input.h"
#include "media/base/audio_bus.h"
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
  // A reference's packets and marks, in the order the app wrote them.
  struct ReferenceListener {
    base::RepeatingCallback<void(const media::AudioBus& bus,
                                 base::TimeTicks audible)>
        packet;
    // A discontinuity (a gap or a new timeline), or with |restart| the
    // app's Reset() (an output device change).
    base::RepeatingCallback<void(bool restart)> mark;
  };
  bool RegisterReference(const std::string& reference, int channels);
  bool PushReference(const std::string& reference,
                     base::span<const float> pcm,
                     base::TimeTicks audible);
  bool MarkReference(const std::string& reference, bool restart);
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
                                                   ReferenceListener listener);
  // |before| runs with each packet's capture time just before the
  // endpoint's open stream hands the packet on.
  base::CallbackListSubscription WatchCapture(
      const std::string& endpoint,
      base::RepeatingCallback<void(base::TimeTicks)> before);
  base::WeakPtr<NativeAudioSources> GetWeakPtr() {
    return weak_factory_.GetWeakPtr();
  }
  size_t ChoiceCountForTest() const { return choices_.size(); }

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

  // One packet (|bus| set) or one mark, as the listeners see it.
  struct ReferenceEvent {
    const media::AudioBus* bus = nullptr;
    base::TimeTicks audible;
    bool restart = false;
  };
  struct Reference {
    int channels = 1;
    std::unique_ptr<base::RepeatingCallbackList<void(const ReferenceEvent&)>>
        listeners;
  };
  struct InputChoice {
    std::string reference;
    std::unique_ptr<base::RepeatingCallbackList<void(const std::string&)>>
        watchers;
    std::unique_ptr<base::RepeatingCallbackList<void(base::TimeTicks)>>
        captures;
  };
  InputChoice& Choice(const std::string& endpoint);
  void SchedulePruneChoice(const std::string& endpoint);
  void PruneChoice(const std::string& endpoint);
  void BeforeCapture(const std::string& endpoint, base::TimeTicks capture);

  std::map<std::string, Source> sources_;
  std::map<std::string, Reference> references_;
  std::map<std::string, InputChoice> choices_;
  SEQUENCE_CHECKER(sequence_checker_);
  base::WeakPtrFactory<NativeAudioSources> weak_factory_{this};
};

// The render-to-capture delay of one capture block (v3 section 5, rule 5):
// the block's capture time minus the audible time of the reference audio
// paired with it. Both are on the one clock, so no constant is involved.
MEDIA_EXPORT base::TimeDelta EchoReferenceDelay(base::TimeTicks capture,
                                                base::TimeTicks audible);

// Pairs one input's app reference with its capture blocks (v3 section 5).
// A reference packet goes to the echo canceller just before the first
// capture block whose capture time is at or after the packet's audible time,
// so the canceller always analyzes what was heard before the capture that
// can hold its echo. A packet that arrives after that block went is late:
// dropped and counted, never paired with a later block. Marks keep their
// place in the packet order.
class MEDIA_EXPORT EchoReferenceAligner {
 public:
  struct Packet {
    std::unique_ptr<media::AudioBus> bus;
    base::TimeTicks audible;
    // A discontinuity comes before this packet.
    bool discontinuity = false;
    // EchoReferenceDelay(capture, audible), set when released.
    base::TimeDelta delay;
  };
  struct Released {
    // The app's Reset() came first: the canceller restarts.
    bool restart = false;
    std::vector<Packet> packets;
  };

  // At most |capacity| packets wait; more drop the oldest (counted).
  explicit EchoReferenceAligner(size_t capacity);
  ~EchoReferenceAligner();
  EchoReferenceAligner(EchoReferenceAligner&&);
  EchoReferenceAligner& operator=(EchoReferenceAligner&&);

  // False when |audible| is not after the last released capture block (late).
  bool Add(std::unique_ptr<media::AudioBus> bus, base::TimeTicks audible);
  // The next added packet follows a discontinuity. Waiting packets heard at
  // or after it are superseded by its new timeline.
  void Discontinuity();
  // Reset(): waiting packets are dropped and the canceller restarts.
  void Restart();
  // The packets to analyze before the capture block at |capture|, in order.
  Released Release(base::TimeTicks capture);

  size_t waiting() const { return queue_.size(); }
  uint64_t late() const { return late_; }
  uint64_t overflowed() const { return overflowed_; }
  uint64_t superseded() const { return superseded_; }
  uint64_t cleared() const { return cleared_; }

 private:
  size_t capacity_;
  std::vector<Packet> queue_;
  base::TimeTicks last_capture_;
  bool discontinuity_ = false;
  bool restart_ = false;
  uint64_t late_ = 0;
  uint64_t overflowed_ = 0;
  uint64_t superseded_ = 0;
  uint64_t cleared_ = 0;
};

// Which echo reference one Alloy input's echo canceller listens to (v3
// section 5): Chromium's native render reference until the app sets a
// playout reference for the input, then the app's. It switches while
// listening, both ways. The audio service's reference provider for the
// input wraps it. The app's reference is paired with the input's capture
// blocks (EchoReferenceAligner).
class MEDIA_EXPORT EchoReferenceSwitch {
 public:
  struct Native {
    // Starts the native reference; false if it couldn't.
    base::RepeatingCallback<bool()> start;
    base::RepeatingClosure stop;
  };
  // Where the app's reference goes: the echo canceller's playout data, and
  // its discontinuities (|restart| for the app's Reset()).
  struct AppSink {
    NativeAudioSources::PlayoutData data;
    base::RepeatingCallback<void(bool restart)> discontinuity;
  };

  EchoReferenceSwitch(base::WeakPtr<NativeAudioSources> sources,
                      std::string endpoint,
                      Native native);
  ~EchoReferenceSwitch();

  // Starts listening, with |sink| for the app's reference. False if the
  // native reference was chosen and couldn't start.
  bool Start(AppSink sink);
  void Stop();
  // The app's reference ID being listened to, or empty.
  const std::string& app_reference() const { return app_reference_; }
  // The current app reference's pairing (empty while native).
  const EchoReferenceAligner* aligner() const {
    return app_reference_.empty() ? nullptr : &aligner_;
  }

 private:
  void Listen();
  void Unlisten();
  void OnChanged(const std::string& reference);
  void OnPacket(const media::AudioBus& bus, base::TimeTicks audible);
  void OnMark(bool restart);
  void OnCapture(base::TimeTicks capture);

  const base::WeakPtr<NativeAudioSources> sources_;
  const std::string endpoint_;
  const Native native_;
  AppSink sink_;
  bool listening_ = false;
  bool native_started_ = false;
  std::string app_reference_;
  EchoReferenceAligner aligner_;
  base::CallbackListSubscription watch_;
  base::CallbackListSubscription app_listener_;
  base::CallbackListSubscription captures_;
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_NATIVE_AUDIO_SOURCES_H_
