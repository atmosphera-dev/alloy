// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/audio_stream_start.h"

#include <utility>

#include "base/check.h"
#include "base/functional/bind.h"
#include "base/location.h"
#include "base/task/sequenced_task_runner.h"
#include "brave/alloy/guest/capture/native_audio_input.h"

namespace alloy::capture {

bool IsValidAudioStartSettings(const AudioStartSettings& settings) {
  return (settings.channels == 1 || settings.channels == 2) &&
         IsValidAudioCapacity(settings.capacity);
}

AudioStreamStart::AudioStreamStart(
    scoped_refptr<base::SequencedTaskRunner> broker_runner,
    Reply reply)
    : AudioStreamStart(std::nullopt, std::move(broker_runner),
                       std::move(reply)) {}

AudioStreamStart::AudioStreamStart(
    std::optional<int> required_channels,
    scoped_refptr<base::SequencedTaskRunner> broker_runner,
    Reply reply)
    : required_channels_(required_channels),
      broker_runner_(std::move(broker_runner)),
      reply_(std::move(reply)) {}

AudioStreamStart::~AudioStreamStart() = default;

bool AudioStreamStart::Started(int channels, size_t capacity) {
  const AudioStartSettings settings{channels, capacity};
  return IsValidAudioStartSettings(settings) &&
         (!required_channels_ || *required_channels_ == channels) &&
         Reserve(settings);
}

bool AudioStreamStart::Fail(CaptureStartFailure reason) {
  return Reserve(base::unexpected(reason));
}

void AudioStreamStart::Cancel() {
  DCHECK(broker_runner_->RunsTasksInCurrentSequence());
  Reply discarded_reply;
  {
    base::AutoLock lock(lock_);
    discarded_reply = std::move(reply_);
  }
}

bool AudioStreamStart::Reserve(Result result) {
  base::AutoLock lock(lock_);
  if (reserved_ || !reply_) {
    return false;
  }
  reserved_ = broker_runner_->PostTask(
      FROM_HERE, base::BindOnce(&AudioStreamStart::Deliver,
                                base::WrapRefCounted(this), std::move(result)));
  return reserved_;
}

void AudioStreamStart::Deliver(Result result) {
  DCHECK(broker_runner_->RunsTasksInCurrentSequence());
  Reply reply;
  {
    base::AutoLock lock(lock_);
    reply = std::move(reply_);
  }
  if (reply) {
    std::move(reply).Run(std::move(result));
  }
}

}  // namespace alloy::capture
