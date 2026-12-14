// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/video_stream_front.h"

#include <utility>

#include "base/check.h"
#include "base/functional/bind.h"

namespace alloy::capture {

VideoStreamFront::VideoStreamFront(
    scoped_refptr<base::SequencedTaskRunner> sequence,
    guest::Owner owner,
    std::optional<std::vector<VideoFrameFormat>> formats,
    Deliver deliver)
    : sequence_(std::move(sequence)),
      owner_(owner),
      formats_(std::move(formats)),
      deliver_(std::move(deliver)) {}

VideoStreamFront::~VideoStreamFront() = default;

bool VideoStreamFront::Configure(size_t capacity) {
  base::AutoLock lock(lock_);
  if (pool_ || ended_) {
    return false;
  }
  pool_ = formats_ ? VideoFramePool::Create(owner_, capacity, *formats_)
                   : VideoFramePool::CreateForDisplay(owner_, capacity);
  if (pool_ && muted_) {
    pool_->SetMuted(true);
  }
  return !!pool_;
}

bool VideoStreamFront::configured() const {
  base::AutoLock lock(lock_);
  return !!pool_;
}

std::optional<VideoFrameSlot> VideoStreamFront::Acquire(
    VideoFrameFormat format) {
  base::AutoLock lock(lock_);
  if (ended_ || !pool_) {
    return std::nullopt;
  }
  auto slot = pool_->Acquire(format);
  if (!slot && VideoFrameLayout::ForFormat(format)) {
    ++busy_drops_;
  }
  return slot;
}

bool VideoStreamFront::WritePlane(VideoFrameCredit credit,
                                  size_t plane,
                                  base::span<const uint8_t> src,
                                  size_t src_stride,
                                  size_t row_bytes,
                                  size_t rows) {
  base::AutoLock lock(lock_);
  return pool_ &&
         pool_->WritePlane(credit, plane, src, src_stride, row_bytes, rows);
}

VideoFramePool::SubmitResult VideoStreamFront::Submit(
    VideoFrameCredit credit,
    base::TimeTicks captured,
    VideoColorSpace color_space) {
  base::AutoLock lock(lock_);
  if (ended_ || !pool_) {
    return VideoFramePool::SubmitResult::kEnded;
  }
  if (captured.is_null() ||
      (!last_capture_.is_null() && captured < last_capture_)) {
    pool_->Abandon(credit);
    return VideoFramePool::SubmitResult::kInvalid;
  }
  const auto result = pool_->Submit(credit);
  if (result != VideoFramePool::SubmitResult::kAccepted) {
    pool_->Abandon(credit);
    return result;
  }
  last_capture_ = captured;
  // A muted submission is accepted, counted and already released.
  if (!pool_->Read(credit).empty()) {
    const auto format = pool_->FormatOf(credit);
    CHECK(format);
    // Posted under the lock, so concurrent producers' frames keep their order.
    sequence_->PostTask(
        FROM_HERE,
        base::BindOnce(deliver_, base::WrapRefCounted(this),
                       SubmittedVideoFrame{{credit, *format}, captured,
                                           color_space}));
  }
  return result;
}

bool VideoStreamFront::Abandon(VideoFrameCredit credit) {
  base::AutoLock lock(lock_);
  return pool_ && pool_->Abandon(credit);
}

bool VideoStreamFront::ended() const {
  base::AutoLock lock(lock_);
  return ended_;
}

uint64_t VideoStreamFront::busy_drops() const {
  base::AutoLock lock(lock_);
  return busy_drops_;
}

base::span<const uint8_t> VideoStreamFront::Read(
    VideoFrameCredit credit) const {
  DCHECK(sequence_->RunsTasksInCurrentSequence());
  base::AutoLock lock(lock_);
  return pool_ ? pool_->Read(credit) : base::span<const uint8_t>();
}

base::ScopedFD VideoStreamFront::DuplicateHandle(
    VideoFrameCredit credit) const {
  DCHECK(sequence_->RunsTasksInCurrentSequence());
  base::AutoLock lock(lock_);
  return pool_ ? pool_->DuplicateHandle(credit) : base::ScopedFD();
}

bool VideoStreamFront::ReleaseSlot(VideoFrameCredit credit) {
  base::AutoLock lock(lock_);
  return pool_ && pool_->Release(credit);
}

bool VideoStreamFront::SetMuted(bool muted) {
  DCHECK(sequence_->RunsTasksInCurrentSequence());
  base::AutoLock lock(lock_);
  if (ended_) {
    return false;
  }
  if (pool_) {
    if (!pool_->SetMuted(muted)) {
      return false;
    }
  } else if (muted_ == muted) {
    return false;
  }
  muted_ = muted;
  return true;
}

void VideoStreamFront::End() {
  DCHECK(sequence_->RunsTasksInCurrentSequence());
  base::AutoLock lock(lock_);
  ended_ = true;
  if (pool_) {
    pool_->Retire();
  }
}

bool WriteVideoFrame(VideoStreamFront& front,
                     VideoFrameFormat format,
                     base::span<const VideoPlaneCopy> planes,
                     base::TimeTicks captured,
                     VideoColorSpace color_space) {
  const auto layout = VideoFrameLayout::ForFormat(format);
  if (!layout || layout->plane_count != planes.size()) {
    return false;
  }
  const auto slot = front.Acquire(format);
  if (!slot) {
    return false;
  }
  for (size_t i = 0; i < layout->plane_count; ++i) {
    const auto& plane = layout->planes[i];
    if (!front.WritePlane(slot->credit, i, planes[i].bytes, planes[i].stride,
                          plane.stride, plane.rows)) {
      front.Abandon(slot->credit);
      return false;
    }
  }
  return front.Submit(slot->credit, captured, color_space) ==
         VideoFramePool::SubmitResult::kAccepted;
}

}  // namespace alloy::capture
