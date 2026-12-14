// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/video_stream_start.h"

#include <utility>

#include "base/check.h"
#include "base/functional/bind.h"
#include "base/location.h"
#include "base/task/sequenced_task_runner.h"
#include "media/base/limits.h"

namespace alloy::capture {

bool IsValidVideoStreamFormat(const VideoStreamFormat& format) {
  return VideoFrameLayout::ForFormat(format.frame).has_value() &&
         format.frame_rate > 0 &&
         format.frame_rate <= media::limits::kMaxFramesPerSecond;
}

VideoStreamStart::VideoStreamStart(
    std::optional<VideoStreamFormat> requested_format,
    scoped_refptr<base::SequencedTaskRunner> broker_runner,
    Reply reply)
    : requested_format_(requested_format),
      broker_runner_(std::move(broker_runner)),
      reply_(std::move(reply)) {}

VideoStreamStart::~VideoStreamStart() = default;

bool VideoStreamStart::Started(VideoStreamFormat actual_format, size_t capacity) {
  if (capacity < 2 || capacity > 8 ||
      (requested_format_ ? actual_format != *requested_format_
                         : !IsValidVideoStreamFormat(actual_format))) {
    return false;
  }
  return Reserve(VideoStartSettings{actual_format, capacity});
}

bool VideoStreamStart::Fail(CaptureStartFailure reason) {
  return Reserve(base::unexpected(reason));
}

void VideoStreamStart::Cancel() {
  DCHECK(broker_runner_->RunsTasksInCurrentSequence());
  Reply discarded_reply;
  {
    base::AutoLock lock(lock_);
    discarded_reply = std::move(reply_);
  }
}

bool VideoStreamStart::Reserve(Result result) {
  base::AutoLock lock(lock_);
  if (reserved_ || !reply_) {
    return false;
  }
  // The app may acquire as soon as Started returns, from any thread.
  if (result.has_value() && front_ && !front_->Configure(result->capacity)) {
    result = base::unexpected(CaptureStartFailure::kError);
  }
  reserved_ = broker_runner_->PostTask(
      FROM_HERE, base::BindOnce(&VideoStreamStart::Deliver,
                                base::WrapRefCounted(this), std::move(result)));
  return reserved_;
}

void VideoStreamStart::Deliver(Result result) {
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

void VideoStreamStart::AttachFront(scoped_refptr<VideoStreamFront> front) {
  base::AutoLock lock(lock_);
  front_ = std::move(front);
}

scoped_refptr<VideoStreamFront> VideoStreamStart::front() const {
  base::AutoLock lock(lock_);
  return front_;
}

}  // namespace alloy::capture
