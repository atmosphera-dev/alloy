// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_AUDIO_STREAM_START_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_AUDIO_STREAM_START_H_

#include <cstddef>
#include <optional>

#include "base/functional/callback.h"
#include "base/memory/ref_counted.h"
#include "base/synchronization/lock.h"
#include "base/types/expected.h"
#include "brave/alloy/guest/capture/audio_stream_front.h"
#include "brave/alloy/guest/capture/capture_outcomes.h"

namespace base {
class SequencedTaskRunner;
}

namespace alloy::capture {

// 48 kHz float32, 1 or 2 channels; capacity in 10 ms packets (v3 4.2).
struct AudioStartSettings {
  int channels;
  size_t capacity;
  bool operator==(const AudioStartSettings&) const = default;
};

bool IsValidAudioStartSettings(const AudioStartSettings& settings);

// The provider's one-shot reply to a pending audio start, with the same
// threading and consumption rules as VideoStreamStart: invalid arguments
// leave the reply available; a valid Started or any Fail consumes it.
class AudioStreamStart : public base::RefCountedThreadSafe<AudioStreamStart> {
 public:
  using Result = base::expected<AudioStartSettings, CaptureStartFailure>;
  using Reply = base::OnceCallback<void(Result)>;

  AudioStreamStart(scoped_refptr<base::SequencedTaskRunner> broker_runner,
                   Reply reply);
  // A microphone start: Started must keep the device's channel count
  // (clarification 4). Display audio starts take either count.
  AudioStreamStart(std::optional<int> required_channels,
                   scoped_refptr<base::SequencedTaskRunner> broker_runner,
                   Reply reply);

  bool Started(int channels, size_t capacity);
  bool Fail(CaptureStartFailure reason);
  // On the broker sequence, before notifying the provider of retirement.
  void Cancel();

  // The stream's any-thread writer (v3 section 4, row 3), attached by the
  // broker before the provider gets the start; null when none was attached.
  void AttachFront(scoped_refptr<AudioStreamFront> front);
  scoped_refptr<AudioStreamFront> front() const;

 private:
  friend class base::RefCountedThreadSafe<AudioStreamStart>;
  ~AudioStreamStart();
  bool Reserve(Result result);
  void Deliver(Result result);

  const std::optional<int> required_channels_;
  const scoped_refptr<base::SequencedTaskRunner> broker_runner_;
  mutable base::Lock lock_;
  Reply reply_ GUARDED_BY(lock_);
  bool reserved_ GUARDED_BY(lock_) = false;
  scoped_refptr<AudioStreamFront> front_ GUARDED_BY(lock_);
};

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_AUDIO_STREAM_START_H_
