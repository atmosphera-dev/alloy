// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_VIDEO_STREAM_START_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_VIDEO_STREAM_START_H_

#include <cstddef>
#include <optional>

#include "base/functional/callback.h"
#include "base/memory/ref_counted.h"
#include "base/synchronization/lock.h"
#include "base/types/expected.h"
#include "brave/alloy/guest/capture/capture_outcomes.h"
#include "brave/alloy/guest/capture/video_frame_pool.h"
#include "brave/alloy/guest/capture/video_stream_front.h"

namespace base {
class SequencedTaskRunner;
}

namespace alloy::capture {

struct VideoStreamFormat {
  VideoFrameFormat frame;
  float frame_rate;
  bool operator==(const VideoStreamFormat&) const = default;
};

struct VideoStartSettings {
  VideoStreamFormat actual_format;
  size_t capacity;
  bool operator==(const VideoStartSettings&) const = default;
};

// Whether |format| can describe a video stream: a valid frame layout and a
// positive frame rate within Chromium's limits.
bool IsValidVideoStreamFormat(const VideoStreamFormat& format);

// The provider's one-shot reply to a pending video start. Calls from producer
// threads reserve the answer synchronously, but the broker consumes it only on
// its own sequence. A camera start must match the browser-selected format
// exactly; a display start (no requested format) accepts any valid format as
// its initial size, since display frames may change size and format per
// frame. Invalid arguments leave the reply available. With a front attached,
// a valid Started creates the front's pool before the answer is posted; a
// pool that can't be created answers ERROR.
class VideoStreamStart : public base::RefCountedThreadSafe<VideoStreamStart> {
 public:
  using Result = base::expected<VideoStartSettings, CaptureStartFailure>;
  using Reply = base::OnceCallback<void(Result)>;

  VideoStreamStart(std::optional<VideoStreamFormat> requested_format,
                    scoped_refptr<base::SequencedTaskRunner> broker_runner,
                    Reply reply);

  bool Started(VideoStreamFormat actual_format, size_t capacity);
  bool Fail(CaptureStartFailure reason);
  // On the broker sequence, before notifying the provider of retirement.
  void Cancel();

  // The stream's any-thread frame slots (v3 section 4, rows 4-5), attached
  // by the broker before the provider gets the start; null when none was.
  void AttachFront(scoped_refptr<VideoStreamFront> front);
  scoped_refptr<VideoStreamFront> front() const;

 private:
  friend class base::RefCountedThreadSafe<VideoStreamStart>;
  ~VideoStreamStart();
  bool Reserve(Result result);
  void Deliver(Result result);

  const std::optional<VideoStreamFormat> requested_format_;
  const scoped_refptr<base::SequencedTaskRunner> broker_runner_;
  mutable base::Lock lock_;
  Reply reply_ GUARDED_BY(lock_);
  bool reserved_ GUARDED_BY(lock_) = false;
  scoped_refptr<VideoStreamFront> front_ GUARDED_BY(lock_);
};

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_VIDEO_STREAM_START_H_
