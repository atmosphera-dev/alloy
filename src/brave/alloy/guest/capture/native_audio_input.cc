// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/native_audio_input.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include "base/check.h"
#include "base/functional/bind.h"
#include "base/task/sequenced_task_runner.h"
#include "media/base/audio_bus.h"

namespace alloy::capture {

NativeAudioInput::NativeAudioInput(int channels,
                                   size_t capacity,
                                   Release release,
                                   RecordingEvents events)
    : release_(std::move(release)),
      events_(std::move(events)),
      bus_(media::AudioBus::Create(channels, kMicrophonePacketFrames)),
      ingress_(capacity) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  CHECK(IsValidAudioCapacity(capacity));
}

NativeAudioInput::~NativeAudioInput() = default;

media::AudioInputStream::OpenOutcome NativeAudioInput::Open() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (revoked_) {
    return OpenOutcome::kFailedDeviceRemoved;
  }
  if (open_) {
    return OpenOutcome::kAlreadyOpen;
  }
  open_ = true;
  return OpenOutcome::kSuccess;
}

void NativeAudioInput::Start(AudioInputCallback* callback) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  DCHECK(open_);
  DCHECK(!callback_);
  if (revoked_) {
    callback->OnError(AudioInputCallback::Error::kStartupFailed);
    return;
  }
  callback_ = callback;
  if (events_.started) {
    std::move(events_.started).Run();
  }
}

void NativeAudioInput::Stop() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  weak_factory_.InvalidateWeakPtrs();
  head_ = queued_ = 0;
  last_capture_ = {};
  if (std::exchange(callback_, nullptr)) {
    NotifyEnded();
  }
}

void NativeAudioInput::Close() {
  Stop();
  NotifyEnded();
  std::move(release_).Run(this);
}

void NativeAudioInput::NotifyEnded() {
  events_.started.Reset();
  if (events_.ended) {
    std::move(events_.ended).Run();
  }
}

double NativeAudioInput::GetMaxVolume() { return 0.0; }
void NativeAudioInput::SetVolume(double volume) {}
double NativeAudioInput::GetVolume() { return 0.0; }
bool NativeAudioInput::SetAutomaticGainControl(bool enabled) { return false; }
bool NativeAudioInput::GetAutomaticGainControl() { return false; }
bool NativeAudioInput::IsMuted() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  return muted_;
}

std::optional<base::CallbackListSubscription>
NativeAudioInput::AddMuteStateChangeCallback(
    base::RepeatingCallback<void(bool)> callback) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  return mute_callbacks_.Add(std::move(callback));
}

void NativeAudioInput::SetMuted(bool muted) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (muted_ != muted) {
    muted_ = muted;
    mute_callbacks_.Notify(muted);
  }
}
void NativeAudioInput::SetOutputDeviceForAec(const std::string& device_id) {}

void NativeAudioInput::SetBeforeCapture(
    base::RepeatingCallback<void(base::TimeTicks)> before) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  before_capture_ = std::move(before);
}

MicrophoneIngressResult NativeAudioInput::PushPacket(
    base::span<const float> planar_pcm,
    base::TimeTicks first_sample_time,
    const media::AudioGlitchInfo& glitch) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!callback_) {
    return MicrophoneIngressResult::kEnded;
  }
  const size_t frames = kMicrophonePacketFrames;
  if (planar_pcm.size() != bus_->channels() * frames ||
      first_sample_time.is_null() || first_sample_time <= last_capture_ ||
      glitch.duration.is_negative() || glitch.duration.is_max() ||
      (glitch.duration.is_zero() != (glitch.count == 0)) ||
      !std::ranges::all_of(planar_pcm, [](float value) {
        return std::isfinite(value);
      })) {
    return MicrophoneIngressResult::kRejectedInvalid;
  }
  if (queued_ == ingress_.size()) {
    return MicrophoneIngressResult::kFull;
  }

  Packet& slot = ingress_[(head_ + queued_) % ingress_.size()];
  base::span(slot.pcm).first(planar_pcm.size()).copy_from(planar_pcm);
  slot.time = first_sample_time;
  slot.glitch = glitch;
  last_capture_ = first_sample_time;
  if (++queued_ == 1) {
    ScheduleDrain();
  }
  return MicrophoneIngressResult::kAccepted;
}

void NativeAudioInput::ScheduleDrain() {
  base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(&NativeAudioInput::DrainOne,
                                weak_factory_.GetWeakPtr()));
}

void NativeAudioInput::DrainOne() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  DCHECK(callback_);
  DCHECK_GT(queued_, 0u);
  const Packet& slot = ingress_[head_];
  const auto time = slot.time;
  const auto glitch = slot.glitch;
  const size_t frames = kMicrophonePacketFrames;
  for (int channel = 0; channel < bus_->channels(); ++channel) {
    bus_->channel(channel).copy_from(
        base::span(slot.pcm).subspan(channel * frames, frames));
  }
  head_ = (head_ + 1) % ingress_.size();
  if (--queued_ != 0) {
    ScheduleDrain();
  }
  if (before_capture_) {
    before_capture_.Run(time);
  }
  callback_->OnData(bus_.get(), time, 1.0, glitch);
}

void NativeAudioInput::Revoke() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  revoked_ = true;
  auto* callback = callback_.get();
  Stop();
  if (callback) {
    callback->OnError(AudioInputCallback::Error::kRuntimeError);
  }
}

}  // namespace alloy::capture
