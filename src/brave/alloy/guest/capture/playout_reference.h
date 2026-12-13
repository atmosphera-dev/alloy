// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_PLAYOUT_REFERENCE_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_PLAYOUT_REFERENCE_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "base/functional/callback.h"

#include "base/memory/ref_counted.h"
#include "base/sequence_checker.h"
#include "base/time/time.h"
#include "base/unguessable_token.h"
#include "brave/alloy/guest/capture/audio_packetizer.h"
#include "brave/alloy/guest/capture/microphone_packet.h"

namespace alloy::capture {

// Where a playout reference's packets go: the AudioService, as an echo
// reference for the inputs set to it. A packet's first_sample is the time
// it is heard.
class PlayoutReferenceTransport {
 public:
  virtual ~PlayoutReferenceTransport() = default;
  virtual void Register(base::UnguessableToken reference, int channels) = 0;
  virtual void Push(base::UnguessableToken reference,
                    MicrophonePacket packet) = 0;
  // Packets Push takes now.
  virtual size_t FreeSlots(base::UnguessableToken reference) const = 0;
  virtual void Revoke(base::UnguessableToken reference) = 0;
  // |freed| runs on the sequence each time a pushed packet left the
  // transport (FreeSlots grew by one).
  virtual void ObserveFreed(base::RepeatingClosure freed) {}
};

// One playout write (v3 section 5): unknown |flags| are INVALID; with
// kDiscontinuity the timeline starts again (|packetizer| is replaced). The
// write's whole packets go to |packets| when it fits |free_slots|. Shared by
// the sequence-bound reference and its any-thread front.
AudioWriteResult WritePlayoutPackets(std::optional<AudioPacketizer>& packetizer,
                                     int channels,
                                     const float* interleaved,
                                     size_t frames,
                                     base::TimeTicks audible,
                                     uint32_t flags,
                                     size_t free_slots,
                                     std::vector<MicrophonePacket>* packets);

// The app's playout reference (v3 section 5): one per output device, shared
// by any number of bindings. Writes are the app's interleaved float32 PCM
// at 48 kHz with the time its first frame is heard, re-chunked into 10 ms
// packets. Used on one sequence.
class PlayoutReference : public base::RefCounted<PlayoutReference> {
 public:
  // The write follows a gap in the app's output (a new timeline).
  static constexpr uint32_t kDiscontinuity = 1u << 0;

  // Null for anything but 1 or 2 channels.
  static scoped_refptr<PlayoutReference> Create(
      int channels,
      std::unique_ptr<PlayoutReferenceTransport> transport);

  base::UnguessableToken id() const { return id_; }
  int channels() const { return channels_; }

  // ACCEPTED, FULL (dropped), INVALID (null, empty, too long, time going
  // backwards without kDiscontinuity, unknown flags) or ENDED.
  AudioWriteResult Write(const float* interleaved,
                         size_t frames,
                         base::TimeTicks audible,
                         uint32_t flags);
  // The output device changed: frames short of a packet are dropped and the
  // next write starts a new timeline.
  void Reset();
  // Packets an any-thread front (PlayoutReferenceFront) already cut from
  // the app's writes; dropped once ended.
  void Deliver(std::vector<MicrophonePacket> packets);
  // Packets the transport takes now (0 once ended), and the transport's
  // freed slots (PlayoutReferenceTransport::ObserveFreed).
  size_t FreeSlots() const;
  void ObserveFreed(base::RepeatingClosure freed);
  // No more writes; the inputs set to it fall back to the native reference.
  void End();

 private:
  friend class base::RefCounted<PlayoutReference>;
  PlayoutReference(int channels,
                   std::unique_ptr<PlayoutReferenceTransport> transport);
  ~PlayoutReference();

  const base::UnguessableToken id_ = base::UnguessableToken::Create();
  const int channels_;
  std::unique_ptr<PlayoutReferenceTransport> transport_;
  std::optional<AudioPacketizer> packetizer_;
  SEQUENCE_CHECKER(sequence_checker_);
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_PLAYOUT_REFERENCE_H_
