// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_CAMERA_STREAM_START_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_CAMERA_STREAM_START_H_

#include <cstddef>

#include "base/functional/callback.h"
#include "base/memory/ref_counted.h"
#include "base/synchronization/lock.h"
#include "base/types/expected.h"
#include "brave/alloy/guest/capture/video_frame_pool.h"

namespace base {
class SequencedTaskRunner;
}

namespace alloy::capture {

struct CameraFormat {
  VideoFrameFormat frame;
  float frame_rate;
  bool operator==(const CameraFormat&) const = default;
};

struct CameraStartSettings {
  CameraFormat actual_format;
  size_t capacity;
  bool operator==(const CameraStartSettings&) const = default;
};

enum class CameraStartFailure { kBusy, kNotFound, kNotAllowed, kError };

// The provider's one-shot reply to a pending camera start. Calls from producer
// threads reserve the answer synchronously, but the broker consumes it only on
// its own sequence. Started must match the browser-selected format exactly;
// invalid arguments leave the reply available.
class CameraStreamStart : public base::RefCountedThreadSafe<CameraStreamStart> {
 public:
  using Result = base::expected<CameraStartSettings, CameraStartFailure>;
  using Reply = base::OnceCallback<void(Result)>;

  CameraStreamStart(CameraFormat requested_format,
                    scoped_refptr<base::SequencedTaskRunner> broker_runner,
                    Reply reply);

  bool Started(CameraFormat actual_format, size_t capacity);
  bool Fail(CameraStartFailure reason);
  // On the broker sequence, before notifying the provider of retirement.
  void Cancel();

 private:
  friend class base::RefCountedThreadSafe<CameraStreamStart>;
  ~CameraStreamStart();
  bool Reserve(Result result);
  void Deliver(Result result);

  const CameraFormat requested_format_;
  const scoped_refptr<base::SequencedTaskRunner> broker_runner_;
  base::Lock lock_;
  Reply reply_ GUARDED_BY(lock_);
  bool reserved_ GUARDED_BY(lock_) = false;
};

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_CAMERA_STREAM_START_H_
