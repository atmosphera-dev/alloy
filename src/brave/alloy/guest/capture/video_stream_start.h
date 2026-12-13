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
#include "brave/alloy/guest/capture/video_frame_pool.h"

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

enum class CaptureStartFailure { kBusy, kNotFound, kNotAllowed, kError };

// Whether |format| can describe a video stream: a valid frame layout and a
// positive frame rate within Chromium's limits.
bool IsValidVideoStreamFormat(const VideoStreamFormat& format);

// The provider's one-shot reply to a pending video start. Calls from producer
// threads reserve the answer synchronously, but the broker consumes it only on
// its own sequence. A camera start must match the browser-selected format
// exactly; a display start (no requested format) accepts any valid format as
// its initial size, since display frames may change size and format per
// frame. Invalid arguments leave the reply available.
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

 private:
  friend class base::RefCountedThreadSafe<VideoStreamStart>;
  ~VideoStreamStart();
  bool Reserve(Result result);
  void Deliver(Result result);

  const std::optional<VideoStreamFormat> requested_format_;
  const scoped_refptr<base::SequencedTaskRunner> broker_runner_;
  base::Lock lock_;
  Reply reply_ GUARDED_BY(lock_);
  bool reserved_ GUARDED_BY(lock_) = false;
};

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_VIDEO_STREAM_START_H_
