// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_NATIVE_AUDIO_INPUT_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_NATIVE_AUDIO_INPUT_H_

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/callback_list.h"
#include "base/containers/span.h"
#include "base/functional/callback.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/sequence_checker.h"
#include "base/time/time.h"
#include "media/audio/audio_io.h"
#include "media/base/audio_glitch_info.h"

namespace media {
class AudioBus;
}  // namespace media

namespace alloy::capture {

inline constexpr int kMicrophonePacketFrames = 480;
inline constexpr int kMicrophoneSampleRate = 48000;
// Per-stream audio capacity in 10 ms packets (v3 section 4, row 2).
inline constexpr size_t kMinAudioCapacity = 8;
inline constexpr size_t kMaxAudioCapacity = 64;
constexpr bool IsValidAudioCapacity(size_t capacity) {
  return capacity >= kMinAudioCapacity && capacity <= kMaxAudioCapacity;
}

enum class MicrophoneIngressResult { kAccepted, kRejectedInvalid, kFull, kEnded };

// Audio utility process endpoint. Construct and use it on the audio manager's
// sequence, only for a capture source authorized by the browser. The manager
// owns the stream via its ordinary input-stream lifetime.
class NativeAudioInput final : public media::AudioInputStream {
 public:
  using Release = base::OnceCallback<void(media::AudioInputStream*)>;

  struct RecordingEvents {
    base::OnceClosure started;
    base::OnceClosure ended;
  };

  // |capacity| must satisfy IsValidAudioCapacity.
  NativeAudioInput(int channels,
                   size_t capacity,
                   Release release,
                   RecordingEvents events = {});
  ~NativeAudioInput() override;

  NativeAudioInput(const NativeAudioInput&) = delete;
  NativeAudioInput& operator=(const NativeAudioInput&) = delete;

  OpenOutcome Open() override;
  void Start(AudioInputCallback* callback) override;
  void Stop() override;
  void Close() override;
  double GetMaxVolume() override;
  void SetVolume(double volume) override;
  double GetVolume() override;
  bool SetAutomaticGainControl(bool enabled) override;
  bool GetAutomaticGainControl() override;
  bool IsMuted() override;
  // The app's mute (clarification 3), pushed to subscribers as it changes
  // rather than polled.
  std::optional<base::CallbackListSubscription> AddMuteStateChangeCallback(
      base::RepeatingCallback<void(bool)> callback) override;
  void SetOutputDeviceForAec(const std::string& device_id) override;
  void SetMuted(bool muted);
  // Runs with each packet's capture time just before the packet goes to the
  // stream's callback, so its echo reference can be paired with it first
  // (v3 section 5).
  void SetBeforeCapture(base::RepeatingCallback<void(base::TimeTicks)> before);

  MicrophoneIngressResult PushPacket(base::span<const float> planar_pcm,
                                    base::TimeTicks first_sample_time,
                                    const media::AudioGlitchInfo& glitch);
  void Revoke();

 private:
  struct Packet {
    std::array<float, 2 * kMicrophonePacketFrames> pcm;
    base::TimeTicks time;
    media::AudioGlitchInfo glitch;
  };

  void ScheduleDrain();
  void DrainOne();
  void NotifyEnded();

  SEQUENCE_CHECKER(sequence_checker_);
  Release release_;
  RecordingEvents events_;
  const std::unique_ptr<media::AudioBus> bus_;
  raw_ptr<AudioInputCallback> callback_ = nullptr;
  std::vector<Packet> ingress_;
  size_t head_ = 0;
  size_t queued_ = 0;
  base::TimeTicks last_capture_;
  bool open_ = false;
  bool revoked_ = false;
  bool muted_ = false;
  base::RepeatingCallbackList<void(bool)> mute_callbacks_;
  base::RepeatingCallback<void(base::TimeTicks)> before_capture_;
  base::WeakPtrFactory<NativeAudioInput> weak_factory_{this};
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_NATIVE_AUDIO_INPUT_H_
