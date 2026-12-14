// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_AUDIO_STREAM_FRONT_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_AUDIO_STREAM_FRONT_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "base/functional/callback.h"
#include "base/memory/ref_counted.h"
#include "base/synchronization/lock.h"
#include "base/task/sequenced_task_runner.h"
#include "base/thread_annotations.h"
#include "base/time/time.h"
#include "brave/alloy/guest/capture/audio_packetizer.h"

namespace alloy::capture {

// One audio stream's app-facing writer (v3 section 1, row 6; section 4,
// row 3). Write is callable from any thread and never waits for the binding
// sequence: it re-chunks under a lock against the stream's free-slot count,
// and posts the accepted packets to the sequence in write order. The sink
// on that sequence returns each slot it frees with AddFreeSlots.
class AudioStreamFront : public base::RefCountedThreadSafe<AudioStreamFront> {
 public:
  // Runs on the sequence with one write's packets. With |publish_gaps|, it
  // also gets the loss to publish at once (a ring's watermark, 2A (k));
  // otherwise the next packet carries it, or the end accounting does.
  using Deliver = base::RepeatingCallback<void(std::vector<MicrophonePacket>,
                                               MicrophonePacketGap)>;

  AudioStreamFront(scoped_refptr<base::SequencedTaskRunner> sequence,
                   Deliver deliver,
                   bool publish_gaps);
  AudioStreamFront(const AudioStreamFront&) = delete;
  AudioStreamFront& operator=(const AudioStreamFront&) = delete;

  // Any thread. INVALID before Start; FULL while the sink has no room for
  // the write's packets (counted as a gap); ENDED once the stream ended.
  AudioWriteResult Write(const float* interleaved,
                         size_t frames,
                         base::TimeTicks first_sample,
                         uint32_t frames_lost_before);
  bool ended() const;

  // The provider's Started, from any thread (AudioStreamStart calls it
  // synchronously): writes are re-chunked from now on, but find no free
  // slots until the sink adds them. Idempotent.
  void Start(int channels);
  // The sequence.
  void AddFreeSlots(size_t slots);
  // Clarification 3: muted writes are accepted, dropped and counted.
  void SetMuted(bool muted);
  // Loss not yet carried by a packet, for the stream's end accounting.
  MicrophonePacketGap pending_gap() const;
  // Later writes return ENDED; nothing more is delivered.
  void End();

 private:
  friend class base::RefCountedThreadSafe<AudioStreamFront>;
  ~AudioStreamFront();

  const scoped_refptr<base::SequencedTaskRunner> sequence_;
  const Deliver deliver_;
  const bool publish_gaps_;
  mutable base::Lock lock_;
  std::optional<AudioPacketizer> packetizer_ GUARDED_BY(lock_);
  size_t free_ GUARDED_BY(lock_) = 0;
  bool accepting_ GUARDED_BY(lock_) = false;
  bool muted_ GUARDED_BY(lock_) = false;
  bool ended_ GUARDED_BY(lock_) = false;
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_AUDIO_STREAM_FRONT_H_
