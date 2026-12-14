// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_VIDEO_STREAM_FRONT_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_VIDEO_STREAM_FRONT_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "base/containers/span.h"
#include "base/files/scoped_file.h"
#include "base/functional/callback.h"
#include "base/memory/ref_counted.h"
#include "base/synchronization/lock.h"
#include "base/task/sequenced_task_runner.h"
#include "base/thread_annotations.h"
#include "base/time/time.h"
#include "brave/alloy/guest/capture/video_frame_pool.h"

namespace alloy::capture {

// One submitted frame, handed to the binding sequence.
struct SubmittedVideoFrame {
  VideoFrameSlot slot;
  base::TimeTicks captured;
  VideoColorSpace color_space = VideoColorSpace::kBt709Limited;
};

// One app plane to copy into a slot: |stride| bytes per source row.
struct VideoPlaneCopy {
  base::span<const uint8_t> bytes;
  size_t stride;
};

// One video stream's app-facing frame slots (v3 section 1, row 6; section 4,
// rows 4-5). Acquire, WritePlane, Submit and Abandon are callable from any
// thread and never wait for the binding sequence: they work on the stream's
// pool under a lock, and Submit posts the frame to the sequence in submit
// order. The consumer there reads the slot and releases it through the front
// it is handed.
class VideoStreamFront : public base::RefCountedThreadSafe<VideoStreamFront> {
 public:
  using Deliver = base::RepeatingCallback<void(scoped_refptr<VideoStreamFront>,
                                               SubmittedVideoFrame)>;

  // Camera streams take frames in one of |formats|; display streams
  // (nullopt) take any format per frame.
  VideoStreamFront(scoped_refptr<base::SequencedTaskRunner> sequence,
                   guest::Owner owner,
                   std::optional<std::vector<VideoFrameFormat>> formats,
                   Deliver deliver);
  VideoStreamFront(const VideoStreamFront&) = delete;
  VideoStreamFront& operator=(const VideoStreamFront&) = delete;

  // Any thread, once: the provider's Started creates the pool for
  // |capacity| (VideoStreamStart calls it before the answer is posted, so
  // the app may acquire as soon as Started returns). False when the pool
  // can't be created, or after End; a second call changes nothing.
  bool Configure(size_t capacity);
  bool configured() const;

  // Any thread. Null before Configure, when every slot is busy (counted as a
  // drop) or once the stream ended (ended() tells the last two apart).
  std::optional<VideoFrameSlot> Acquire(VideoFrameFormat format);
  bool WritePlane(VideoFrameCredit credit,
                  size_t plane,
                  base::span<const uint8_t> src,
                  size_t src_stride,
                  size_t row_bytes,
                  size_t rows);
  // Once per acquired slot. INVALID also for a capture time before the last
  // submitted frame's; the slot then returns to the pool.
  VideoFramePool::SubmitResult Submit(VideoFrameCredit credit,
                                      base::TimeTicks captured,
                                      VideoColorSpace color_space);
  // An unsubmitted slot the app released.
  bool Abandon(VideoFrameCredit credit);
  bool ended() const;
  uint64_t busy_drops() const;

  // The sequence: the consumer's reads and releases of submitted slots.
  base::span<const uint8_t> Read(VideoFrameCredit credit) const;
  base::ScopedFD DuplicateHandle(VideoFrameCredit credit) const;
  bool ReleaseSlot(VideoFrameCredit credit);
  // Clarification 3: frames submitted while muted are accepted and dropped.
  bool SetMuted(bool muted);
  // Later calls find the stream ended; held slots stay safe to release.
  void End();

 private:
  friend class base::RefCountedThreadSafe<VideoStreamFront>;
  ~VideoStreamFront();

  const scoped_refptr<base::SequencedTaskRunner> sequence_;
  const guest::Owner owner_;
  const std::optional<std::vector<VideoFrameFormat>> formats_;
  const Deliver deliver_;
  mutable base::Lock lock_;
  std::unique_ptr<VideoFramePool> pool_ GUARDED_BY(lock_);  // Once configured.
  bool muted_ GUARDED_BY(lock_) = false;
  bool ended_ GUARDED_BY(lock_) = false;
  base::TimeTicks last_capture_ GUARDED_BY(lock_);
  uint64_t busy_drops_ GUARDED_BY(lock_) = 0;
};

// Copies one whole frame of |format| from |planes| into a slot of |front|
// and submits it (the regular views' and guest client's whole-frame writer).
// False when the front refuses any step; an unsubmitted slot is returned.
bool WriteVideoFrame(VideoStreamFront& front,
                     VideoFrameFormat format,
                     base::span<const VideoPlaneCopy> planes,
                     base::TimeTicks captured,
                     VideoColorSpace color_space);

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_VIDEO_STREAM_FRONT_H_
