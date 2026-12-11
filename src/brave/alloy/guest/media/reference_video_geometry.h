// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_VIDEO_GEOMETRY_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_VIDEO_GEOMETRY_H_

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

namespace alloy::reference {

struct RecordingSize {
  int width, height;
  bool operator==(const RecordingSize&) const = default;
  size_t RowBytes() const { return size_t(width) * 4; }
  size_t Bytes() const { return RowBytes() * height; }
};

inline std::optional<RecordingSize> NativeRecordingSize(int width, int height, size_t stride) {
  if (width <= 0 || height <= 0) return std::nullopt;
  // Matroska's BITMAPINFOHEADER stores the byte count in 32 bits.
  if (uint64_t(width) * height * 4 > std::numeric_limits<uint32_t>::max()) return std::nullopt;
  RecordingSize size{width, height};
  if (stride < size.RowBytes()) return std::nullopt;
  return size;
}

class RecordingGeometry {
 public:
  bool NeedsSegment(RecordingSize size) const { return size_ != size; }

  void BeginSegment(RecordingSize size, uint64_t pts_us) {
    size_ = size;
    // FFmpeg's Matroska output uses millisecond ticks. Cutting on that grid
    // preserves rounding of the original timeline across a resize.
    base_us_ = pts_us - pts_us % 1000;
  }

  uint64_t base_us() const { return base_us_; }
  uint64_t SegmentPts(uint64_t pts_us) const { return pts_us - base_us_; }

 private:
  std::optional<RecordingSize> size_;
  uint64_t base_us_ = 0;
};

}  // namespace alloy::reference
#endif
