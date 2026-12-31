// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_STREAM_FRAME_INFO_H_
#define BRAVE_ALLOY_GUEST_STREAM_FRAME_INFO_H_
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <sys/types.h>
#include "brave/alloy/guest/media/gpu_types.h"
#include "brave/alloy/guest/protocol/session.h"
namespace alloy::guest::stream {
inline constexpr char kObserveCpuOperation[] = "observe-cpu";
// Transport identity and loss counters survive producer replacement.
struct FrameProgress {
  uint64_t next_token = 1;
  std::array<uint64_t, 2> sequence = {}, dropped = {};
};

// Shared resource metadata. CPU and GPU producers use the same M3 owner,
// announcement, credit and release contract, not each other's pool internals.
struct FrameInfo {
  Owner owner;
  uint64_t token = 0, generation = 0, sequence = 0, dropped = 0, time_us = 0, surface = 0;
  int width = 0, height = 0;
  size_t stride = 0, bytes = 0;
  bool has_reference = false;
  uint64_t reference_time_us = 0;
  int64_t source_time_us = 0;
  media::GpuLayout gpu;
  bool adverts_hidden = false;  // Taken after the first round of hiding was drawn.
};
inline bool IsAdvancingCpuPicture(const FrameInfo& info) {
  // A new Viz capturer stamps its first delivered picture at zero. That
  // picture can be the blank rebind frame, rather than resumed capture.
  return info.surface == 0 && info.gpu.planes.empty() && info.has_reference &&
         info.source_time_us > 0;
}
inline bool FrameBytes(int width, int height, size_t* stride, size_t* bytes) {
  if (width <= 0 || height <= 0 ||
      static_cast<size_t>(width) > std::numeric_limits<size_t>::max() / 4) return false;
  *stride = static_cast<size_t>(width) * 4;
  if (static_cast<size_t>(height) > static_cast<size_t>(std::numeric_limits<off_t>::max()) / *stride) return false;
  *bytes = *stride * static_cast<size_t>(height); return true;
}
bool PackFrame(const FrameInfo& info, std::string* payload);
bool UnpackFrame(const Owner& owner, const std::string& payload, FrameInfo* info);
}  // namespace alloy::guest::stream
#endif
