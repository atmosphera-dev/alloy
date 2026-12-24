// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_DEVTOOLS_CHUNKER_H_
#define BRAVE_ALLOY_GUEST_DEVTOOLS_CHUNKER_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alloy::guest::devtools {

// Well below ALLOY_GUEST_MAX_CONTROL_PAYLOAD (2 MiB + 512 B).
inline constexpr size_t kDefaultCdpChunkSize = 512 * 1024;
inline constexpr size_t kMaxCdpMessageSize = 64 * 1024 * 1024;

struct CdpChunk {
  uint64_t sequence = 0;
  size_t total_size = 0;
  size_t offset = 0;
  std::string data;
};

// Splits a payload into ordered chunks no larger than max_chunk bytes.
// Returns std::nullopt if max_chunk == 0 or payload.size() > max_total.
// An empty payload produces a single empty chunk with total_size = 0.
std::optional<std::vector<CdpChunk>> SplitCdpPayload(
    uint64_t sequence,
    std::string_view payload,
    size_t max_chunk = kDefaultCdpChunkSize,
    size_t max_total = kMaxCdpMessageSize);

// Incrementally reassembles ordered CdpChunk frames without pre-allocating
// untrusted total_size bytes up front.
class CdpReassembler {
 public:
  enum class Status {
    kNeedMore,
    kComplete,
    kInvalid,
  };

  explicit CdpReassembler(size_t max_total = kMaxCdpMessageSize);

  Status Push(const CdpChunk& chunk, std::string* complete_out);
  void Reset();

 private:
  void ResetStreamState();

  size_t max_total_;
  bool active_ = false;
  bool has_last_completed_sequence_ = false;
  uint64_t active_sequence_ = 0;
  uint64_t last_completed_sequence_ = 0;
  size_t expected_total_size_ = 0;
  size_t current_offset_ = 0;
  std::string buffer_;
};

}  // namespace alloy::guest::devtools

#endif  // BRAVE_ALLOY_GUEST_DEVTOOLS_CHUNKER_H_
