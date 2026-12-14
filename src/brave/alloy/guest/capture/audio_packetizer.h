// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_AUDIO_PACKETIZER_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_AUDIO_PACKETIZER_H_

#include <cstddef>
#include <cstdint>
#include <vector>

#include "base/time/time.h"
#include "brave/alloy/guest/capture/microphone_packet.h"
#include "brave/alloy/guest/capture/microphone_packet_delivery.h"

namespace alloy::capture {

inline constexpr size_t kAudioPacketFrames = 480;  // 10 ms at 48 kHz.
inline constexpr int kAudioSampleRate = 48000;
inline constexpr size_t kMaxAudioWriteFrames = 8192;

// The app's answer to one audio write (v3 section 4, row 3).
enum class AudioWriteResult { kAccepted, kFull, kInvalid, kEnded };

// Turns the app's interleaved float32 writes for one stream into planar
// 10 ms packets. Frames short of a whole packet wait for the next write.
// A write is all or nothing: if its whole packets don't fit the free slots,
// it's dropped with the waiting frames, and the next packet carries the gap.
class AudioPacketizer {
 public:
  explicit AudioPacketizer(int channels);
  ~AudioPacketizer();

  // |time| is the capture time of the write's first frame. On kAccepted,
  // the write's whole packets are appended to |packets|. While |accepting|
  // is false (before recording begins), valid unmuted writes return kFull
  // and count as a gap without buffering partial frames.
  AudioWriteResult Write(const float* interleaved,
                         size_t frames,
                         base::TimeTicks time,
                         uint32_t frames_lost_before,
                         size_t free_slots,
                         std::vector<MicrophonePacket>* packets,
                         bool accepting = true);

  // Loss not yet attached to a packet, for the stream's end record.
  MicrophonePacketGap pending_gap() const;
  // Hands that loss to a transport that records it at once (a ring's
  // watermark); the next packet no longer carries it.
  MicrophonePacketGap TakePendingGap();
  uint64_t invalid_writes() const { return invalid_writes_; }

  // Clarification 3: while muted, valid writes are accepted but dropped,
  // with the waiting frames: counted, and carried as a gap by the next
  // packet. Invalid writes stay INVALID.
  void SetMuted(bool muted);
  uint64_t muted_frames() const { return muted_frames_; }

 private:
  void Lose(uint64_t frames);

  const size_t channels_;
  // Interleaved frames waiting for a whole packet, and the first one's time.
  std::vector<float> waiting_;
  base::TimeTicks waiting_time_;
  base::TimeTicks last_time_;
  uint64_t lost_frames_ = 0;
  unsigned int lost_events_ = 0;
  uint64_t invalid_writes_ = 0;
  bool muted_ = false;
  uint64_t muted_frames_ = 0;
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_AUDIO_PACKETIZER_H_
