// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_PLAYOUT_REFERENCE_FRONT_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_PLAYOUT_REFERENCE_FRONT_H_

#include <cstddef>
#include <cstdint>
#include <map>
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
// packets under a lock (WritePlayoutPackets) and fanned out, in write order,
// to every attached consumer on its own sequence: the regular views' sink
// and one ring per guest binding. Each consumer has its own free-slot
// mirror; one that can't take a write misses it (a gap) and gets a
// discontinuity before its next packets, so a slow consumer never holds up
// the writer or the others. The write's result is the front's own: FULL
// only while no consumer is attached.
class PlayoutReferenceFront
    : public base::RefCountedThreadSafe<PlayoutReferenceFront> {
 public:
  using Deliver = base::RepeatingCallback<void(PlayoutDelivery)>;
  using ConsumerId = uint64_t;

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
  // and every consumer gets a restart, in order with the packets.
  void Reset();
  // A consumer: |deliver| runs on |sequence| with what it takes of each
  // write; |ended| runs there once if the front ends while it is attached.
  // It starts with no free slots. 0 when the front ended or an argument is
  // missing.
  ConsumerId Attach(scoped_refptr<base::SequencedTaskRunner> sequence,
                    Deliver deliver,
                    base::OnceClosure ended = {});
  // Nothing more is posted to |consumer|; idempotent.
  void Detach(ConsumerId consumer);
  // The consumer's sequence: slots it can take again.
  void AddFreeSlots(ConsumerId consumer, size_t slots);
  // Later writes are ENDED; nothing more is delivered, and each attached
  // consumer's |ended| runs.
  void End();
  bool ended() const;
  // Writes |consumer| missed (tests and receipts).
  uint64_t missed(ConsumerId consumer) const;

 private:
  friend class base::RefCountedThreadSafe<PlayoutReferenceFront>;
  struct Consumer {
    scoped_refptr<base::SequencedTaskRunner> sequence;
    Deliver deliver;
    base::OnceClosure ended;
    size_t free = 0;
    bool gap = false;
    uint64_t missed = 0;
  };
  explicit PlayoutReferenceFront(int channels);
  ~PlayoutReferenceFront();
  void DeliverToConsumer(ConsumerId id,
                         Deliver deliver,
                         PlayoutDelivery delivery);

  const int channels_;
  mutable base::Lock lock_;
  std::optional<AudioPacketizer> packetizer_ GUARDED_BY(lock_);
  std::map<ConsumerId, Consumer> consumers_ GUARDED_BY(lock_);
  ConsumerId next_consumer_ GUARDED_BY(lock_) = 0;
  bool ended_ GUARDED_BY(lock_) = false;
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_PLAYOUT_REFERENCE_FRONT_H_
