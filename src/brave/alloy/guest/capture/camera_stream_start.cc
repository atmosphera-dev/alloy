// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/camera_stream_start.h"

#include <utility>

#include "base/check.h"
#include "base/functional/bind.h"
#include "base/location.h"
#include "base/task/sequenced_task_runner.h"

namespace alloy::capture {

CameraStreamStart::CameraStreamStart(
    CameraFormat requested_format,
    scoped_refptr<base::SequencedTaskRunner> broker_runner,
    Reply reply)
    : requested_format_(requested_format),
      broker_runner_(std::move(broker_runner)),
      reply_(std::move(reply)) {}

CameraStreamStart::~CameraStreamStart() = default;

bool CameraStreamStart::Started(CameraFormat actual_format, size_t capacity) {
  if (capacity < 2 || capacity > 8 || actual_format != requested_format_) {
    return false;
  }
  return Reserve(CameraStartSettings{actual_format, capacity});
}

bool CameraStreamStart::Fail(CameraStartFailure reason) {
  return Reserve(base::unexpected(reason));
}

void CameraStreamStart::Cancel() {
  DCHECK(broker_runner_->RunsTasksInCurrentSequence());
  Reply discarded_reply;
  {
    base::AutoLock lock(lock_);
    discarded_reply = std::move(reply_);
  }
}

bool CameraStreamStart::Reserve(Result result) {
  base::AutoLock lock(lock_);
  if (reserved_ || !reply_) {
    return false;
  }
  reserved_ = broker_runner_->PostTask(
      FROM_HERE, base::BindOnce(&CameraStreamStart::Deliver,
                                base::WrapRefCounted(this), std::move(result)));
  return reserved_;
}

void CameraStreamStart::Deliver(Result result) {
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
