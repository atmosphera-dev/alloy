// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/devtools/chunker.h"

#include <algorithm>
#include <utility>

namespace alloy::guest::devtools {

std::optional<std::vector<CdpChunk>> SplitCdpPayload(uint64_t sequence,
                                                     std::string_view payload,
                                                     size_t max_chunk,
                                                     size_t max_total) {
  if (max_chunk == 0 || payload.size() > max_total) {
    return std::nullopt;
  }

  std::vector<CdpChunk> chunks;
  if (payload.empty()) {
    chunks.push_back(CdpChunk{
        .sequence = sequence,
        .total_size = 0,
        .offset = 0,
        .data = {},
    });
    return chunks;
  }

  const size_t total_size = payload.size();
  const size_t count = (total_size - 1) / max_chunk + 1;
  chunks.reserve(count);

  size_t offset = 0;
  while (offset < total_size) {
    const size_t len = std::min(max_chunk, total_size - offset);
    chunks.push_back(CdpChunk{
        .sequence = sequence,
        .total_size = total_size,
        .offset = offset,
        .data = std::string(payload.substr(offset, len)),
    });
    offset += len;
  }
  return chunks;
}

CdpReassembler::CdpReassembler(size_t max_total) : max_total_(max_total) {}

CdpReassembler::Status CdpReassembler::Push(const CdpChunk& chunk,
                                            std::string* complete_out) {
  if (chunk.total_size > max_total_) {
    ResetStreamState();
    return Status::kInvalid;
  }

  if (!active_) {
    if (has_last_completed_sequence_ &&
        chunk.sequence <= last_completed_sequence_) {
      return Status::kInvalid;
    }
    if (chunk.offset != 0 || chunk.data.size() > chunk.total_size ||
        (chunk.total_size > 0 && chunk.data.empty())) {
      return Status::kInvalid;
    }

    if (chunk.total_size == 0) {
      has_last_completed_sequence_ = true;
      last_completed_sequence_ = chunk.sequence;
      if (complete_out) {
        complete_out->clear();
      }
      return Status::kComplete;
    }

    if (chunk.data.size() == chunk.total_size) {
      has_last_completed_sequence_ = true;
      last_completed_sequence_ = chunk.sequence;
      if (complete_out) {
        *complete_out = chunk.data;
      }
      return Status::kComplete;
    }

    // Never pre-allocate untrusted chunk.total_size bytes up front.
    buffer_.assign(chunk.data);
    active_ = true;
    active_sequence_ = chunk.sequence;
    expected_total_size_ = chunk.total_size;
    current_offset_ = chunk.data.size();
    return Status::kNeedMore;
  }

  if (chunk.sequence != active_sequence_ ||
      chunk.total_size != expected_total_size_ ||
      chunk.offset != current_offset_ || chunk.data.empty() ||
      chunk.data.size() > expected_total_size_ - current_offset_) {
    ResetStreamState();
    return Status::kInvalid;
  }

  buffer_.append(chunk.data);
  current_offset_ += chunk.data.size();

  if (current_offset_ == expected_total_size_) {
    const uint64_t completed_sequence = active_sequence_;
    if (complete_out) {
      *complete_out = std::move(buffer_);
    }
    ResetStreamState();
    has_last_completed_sequence_ = true;
    last_completed_sequence_ = completed_sequence;
    return Status::kComplete;
  }

  return Status::kNeedMore;
}

void CdpReassembler::Reset() {
  ResetStreamState();
  has_last_completed_sequence_ = false;
  last_completed_sequence_ = 0;
}

void CdpReassembler::ResetStreamState() {
  active_ = false;
  active_sequence_ = 0;
  expected_total_size_ = 0;
  current_offset_ = 0;
  std::string().swap(buffer_);
}

}  // namespace alloy::guest::devtools
