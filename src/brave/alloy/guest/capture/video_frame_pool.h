// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_VIDEO_FRAME_POOL_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_VIDEO_FRAME_POOL_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "base/containers/span.h"
#include "base/files/scoped_file.h"
#include "brave/alloy/guest/protocol/session.h"

namespace alloy::capture {

enum class VideoPixelFormat { kArgb8888, kNv12, kYuy2 };
// A YUV frame's colour space (v3 section 2; BT.709 limited by default).
// ARGB frames are always sRGB.
enum class VideoColorSpace { kBt709Limited, kBt709Full, kBt601Limited, kBt601Full };

struct VideoFrameFormat {
  int width;
  int height;
  VideoPixelFormat pixel_format;
  bool operator==(const VideoFrameFormat&) const = default;
};

struct VideoFramePlane {
  size_t offset;
  size_t stride;
  size_t rows;
};

struct VideoFrameLayout {
  std::array<VideoFramePlane, 2> planes{};
  size_t plane_count = 0;
  size_t bytes = 0;
  static std::optional<VideoFrameLayout> ForFormat(VideoFrameFormat format);
};

struct VideoFrameCredit {
  guest::Owner owner;
  uint64_t token;
  size_t slot;
  bool operator==(const VideoFrameCredit&) const = default;
};

struct VideoFrameSlot {
  VideoFrameCredit credit;
  VideoFrameFormat format;
};

// One pool per video stream. The supplying adapter owns its sequence. Frames
// can use any size/pixel format in the stream's catalog snapshot. Slots are
// preallocated for that snapshot, and the consumer only receives sealed FDs.
class VideoFramePool {
 public:
  enum class SubmitResult { kAccepted, kInvalid, kEnded };

  static std::unique_ptr<VideoFramePool> Create(
      guest::Owner owner,
      size_t capacity,
      base::span<const VideoFrameFormat> formats);
  // Display streams: every frame may have its own size and pixel format.
  // A free slot grows (as a fresh sealed slot) when a frame needs more room.
  static std::unique_ptr<VideoFramePool> CreateForDisplay(guest::Owner owner,
                                                          size_t capacity);
  ~VideoFramePool();
  VideoFramePool(const VideoFramePool&) = delete;
  VideoFramePool& operator=(const VideoFramePool&) = delete;

  std::optional<VideoFrameSlot> Acquire(VideoFrameFormat format);
  bool WritePlane(VideoFrameCredit credit,
                  size_t plane,
                  base::span<const uint8_t> src,
                  size_t src_stride,
                  size_t row_bytes,
                  size_t rows);
  // A receiver can keep its mapping of a slot, so the bytes themselves stay out
  // of the slot while muted. A frame that a mute found or that was written during
  // one is dropped, also when the mute ends before its submission.
  // A valid submission while muted is accepted and counted as dropped. It
  // releases its slot immediately and neither Read nor DuplicateHandle will
  // expose that lease to a consumer.
  SubmitResult Submit(VideoFrameCredit credit);
  // Returns true only for a live state change. The transport publishes that
  // change on the same ordered path as frames. A mute wipes the frames that the
  // app holds at that moment.
  bool SetMuted(bool muted);
  // Regular and guest transport read only submitted leases. A lease may be
  // retained across retirement, but consumer delivery must stop immediately.
  base::span<const uint8_t> Read(VideoFrameCredit credit) const;
  // The format an acquired or submitted slot was acquired for.
  std::optional<VideoFrameFormat> FormatOf(VideoFrameCredit credit) const;
  base::ScopedFD DuplicateHandle(VideoFrameCredit credit) const;
  bool Abandon(VideoFrameCredit credit);
  bool Release(VideoFrameCredit credit);
  void Retire();
  bool ended() const { return ended_; }
  uint64_t dropped() const { return dropped_; }

 private:
  struct Slot;
  VideoFramePool(guest::Owner owner, std::vector<VideoFrameFormat> formats,
                 bool any_format);
  const Slot* Find(VideoFrameCredit credit) const;
  Slot* Find(VideoFrameCredit credit);
  void WithholdHeldFrames();

  const guest::Owner owner_;
  const std::vector<VideoFrameFormat> formats_;
  const bool any_format_;
  std::vector<std::unique_ptr<Slot>> slots_;
  uint64_t next_token_ = 1;
  uint64_t dropped_ = 0;
  bool muted_ = false;
  bool ended_ = false;
};

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_VIDEO_FRAME_POOL_H_
