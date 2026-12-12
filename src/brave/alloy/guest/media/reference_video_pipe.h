// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_VIDEO_PIPE_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_VIDEO_PIPE_H_
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
namespace alloy::reference::video_pipe {
// App-only, single-track Matroska raw BGRA input to the existing FFmpeg child.
// SimpleBlock PTS comes from each incoming picture, not an audio-origin CFR
// grid. TimestampScale=1000 ns gives microseconds. No lacing or inter prediction.
// Format: https://www.matroska.org/technical/notes.html
using Bytes = std::vector<uint8_t>;
inline void Append(Bytes& out, const Bytes& bytes) { out.insert(out.end(), bytes.begin(), bytes.end()); }
inline Bytes Integer(uint64_t value) {
  unsigned size = 1;
  while (size < 8 && (value >> (size * 8))) ++size;
  Bytes out;
  while (size) out.push_back(static_cast<uint8_t>(value >> (--size * 8)));
  return out;
}
inline Bytes Size(uint64_t value) {
  unsigned size = 1;
  while (size < 8 && value >= (uint64_t{1} << (size * 7)) - 1) ++size;
  value |= uint64_t{1} << (size * 7);
  Bytes out;
  while (size) out.push_back(static_cast<uint8_t>(value >> (--size * 8)));
  return out;
}
inline Bytes Element(uint64_t id, const Bytes& payload) {
  auto out = Integer(id); Append(out, Size(payload.size())); Append(out, payload); return out;
}
inline Bytes UInt(uint64_t id, uint64_t value) { return Element(id, Integer(value)); }
inline Bytes Text(uint64_t id, const std::string& value) { return Element(id, Bytes(value.begin(), value.end())); }
inline void Little(Bytes& out, uint32_t value, unsigned size) {
  for (unsigned i = 0; i < size; ++i) out.push_back(static_cast<uint8_t>(value >> (8 * i)));
}
inline Bytes Header(uint32_t width, uint32_t height) {
  Bytes ebml;
  for (auto field : {UInt(0x4286, 1), UInt(0x42f7, 1), UInt(0x42f2, 4), UInt(0x42f3, 8),
                     Text(0x4282, "matroska"), UInt(0x4287, 2), UInt(0x4285, 2)}) Append(ebml, field);
  auto out = Element(0x1a45dfa3, ebml);
  Append(out, {0x18, 0x53, 0x80, 0x67, 0x01, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff});
  Bytes info;
  for (auto field : {UInt(0x2ad7b1, 1000), Text(0x4d80, "Alloy reference"), Text(0x5741, "Alloy reference")}) Append(info, field);
  Append(out, Element(0x1549a966, info));
  // BITMAPINFOHEADER: uncompressed 32-bit BGRA, negative height means top-down.
  Bytes bitmap;
  Little(bitmap, 40, 4); Little(bitmap, width, 4); Little(bitmap, 0u - height, 4);
  Little(bitmap, 1, 2); Little(bitmap, 32, 2); Little(bitmap, 0, 4);
  Little(bitmap, width * height * 4, 4);
  for (int i = 0; i < 4; ++i) Little(bitmap, 0, 4);
  auto video = UInt(0xb0, width); Append(video, UInt(0xba, height));
  Bytes track;
  for (auto field : {UInt(0xd7, 1), UInt(0x73c5, 1), UInt(0x83, 1), UInt(0x9c, 0),
                     Text(0x86, "V_MS/VFW/FOURCC"), Element(0x63a2, bitmap),
                     UInt(0x23e383, 16666667), Element(0xe0, video)}) Append(track, field);
  Append(out, Element(0x1654ae6b, Element(0xae, track)));
  return out;
}
inline Bytes PicturePrefix(uint64_t pts_us, size_t pixel_bytes) {
  // One finite cluster per picture keeps signed block timestamp zero, including
  // long recordings/discontinuities. Pixel bytes follow directly without a copy.
  auto timestamp = UInt(0xe7, pts_us);
  auto block = Integer(0xa3); Append(block, Size(pixel_bytes + 4));
  Append(block, {0x81, 0, 0, 0x80});
  auto out = Integer(0x1f43b675);
  Append(out, Size(timestamp.size() + block.size() + pixel_bytes));
  Append(out, timestamp); Append(out, block); return out;
}
}  // namespace alloy::reference::video_pipe
#endif
