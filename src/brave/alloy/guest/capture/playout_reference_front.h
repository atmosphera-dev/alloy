// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_PLAYOUT_REFERENCE_FRONT_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_PLAYOUT_REFERENCE_FRONT_H_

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
#include "brave/alloy/guest/capture/playout_reference.h"

namespace alloy::capture {

// The app-facing half of a playout reference (v3 section 5): Write and Reset
// are callable from any thread and never wait. A write is cut into 10 ms
// packets under a lock (WritePlayoutPackets) against a mirror of the
// consumer's free slots, and its packets are posted, in write order, to the
// consumer's sequence. Until a consumer attaches there are no free slots, so
// whole-packet writes are FULL (a guest view's reference is only stored until
// phase 2C).
class PlayoutReferenceFront
    : public base::RefCountedThreadSafe<PlayoutReferenceFront> {
 public:
  using Deliver = base::RepeatingCallback<void(PlayoutDelivery)>;

  // Null unless |sample_rate| is 48000 and |channels| 1 or 2.
  static scoped_refptr<PlayoutReferenceFront> Create(int sample_rate,
                                                     int channels);
  PlayoutReferenceFront(const PlayoutReferenceFront&) = delete;
  PlayoutReferenceFront& operator=(const PlayoutReferenceFront&) = delete;

  int channels() const { return channels_; }

  // Any thread: ACCEPTED, FULL, INVALID or ENDED, as PlayoutReference::Write.
  AudioWriteResult Write(const float* interleaved,
                         size_t frames,
                         base::TimeTicks audible,
                         uint32_t flags);
  // Any thread: frames short of a packet are dropped; a new timeline starts
  // and the consumer gets a restart, in order with the packets.
  void Reset();
  // Once: |deliver| runs on |sequence| with each accepted write's packets.
  // False when a consumer is already attached or the front ended.
  bool Attach(scoped_refptr<base::SequencedTaskRunner> sequence,
              Deliver deliver);
  // The consumer's sequence: slots it can take again.
  void AddFreeSlots(size_t slots);
  // Later writes are ENDED; nothing more is delivered.
  void End();
  bool ended() const;

 private:
  friend class base::RefCountedThreadSafe<PlayoutReferenceFront>;
  explicit PlayoutReferenceFront(int channels);
  ~PlayoutReferenceFront();

  const int channels_;
  mutable base::Lock lock_;
  std::optional<AudioPacketizer> packetizer_ GUARDED_BY(lock_);
  scoped_refptr<base::SequencedTaskRunner> sequence_ GUARDED_BY(lock_);
  Deliver deliver_ GUARDED_BY(lock_);
  size_t free_ GUARDED_BY(lock_) = 0;
  bool ended_ GUARDED_BY(lock_) = false;
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_PLAYOUT_REFERENCE_FRONT_H_
