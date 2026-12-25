// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/devtools/chunker.h"

#include <cstddef>
#include <limits>
#include <string>
#include <vector>

#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::devtools {
namespace {

std::string MakePatternPayload(size_t size) {
  std::string out(size, '\0');
  for (size_t i = 0; i < size; ++i) {
    out[i] = static_cast<char>('a' + (i % 26));
  }
  return out;
}

TEST(CdpChunkerTest, ConstantsMatchSpec) {
  EXPECT_EQ(kDefaultCdpChunkSize, 512u * 1024u);
  EXPECT_EQ(kMaxCdpMessageSize, 64u * 1024u * 1024u);
}

TEST(CdpChunkerTest, SplitRejectsZeroChunkSizeAndOversizedPayload) {
  EXPECT_FALSE(SplitCdpPayload(1, "abc", /*max_chunk=*/0).has_value());
  EXPECT_FALSE(
      SplitCdpPayload(1, "abcd", /*max_chunk=*/2, /*max_total=*/3).has_value());
}

TEST(CdpChunkerTest, EmptyPayloadRoundTripsAsSingleChunk) {
  const auto chunks = SplitCdpPayload(/*sequence=*/0, "");
  ASSERT_TRUE(chunks.has_value());
  ASSERT_EQ(chunks->size(), 1u);
  EXPECT_EQ((*chunks)[0].sequence, 0u);
  EXPECT_EQ((*chunks)[0].total_size, 0u);
  EXPECT_EQ((*chunks)[0].offset, 0u);
  EXPECT_TRUE((*chunks)[0].data.empty());

  CdpReassembler reassembler;
  std::string out = "stale";
  EXPECT_EQ(reassembler.Push((*chunks)[0], &out),
            CdpReassembler::Status::kComplete);
  EXPECT_TRUE(out.empty());
}

TEST(CdpChunkerTest, SingleAndExactMultiplePayloadsRoundTrip) {
  CdpReassembler reassembler;
  std::string out;

  const auto single = SplitCdpPayload(/*sequence=*/1, "hello", /*max_chunk=*/8);
  ASSERT_TRUE(single.has_value());
  ASSERT_EQ(single->size(), 1u);
  EXPECT_EQ(reassembler.Push((*single)[0], &out),
            CdpReassembler::Status::kComplete);
  EXPECT_EQ(out, "hello");

  const auto exact =
      SplitCdpPayload(/*sequence=*/2, "12345678", /*max_chunk=*/4);
  ASSERT_TRUE(exact.has_value());
  ASSERT_EQ(exact->size(), 2u);
  EXPECT_EQ((*exact)[0].offset, 0u);
  EXPECT_EQ((*exact)[1].offset, 4u);
  EXPECT_EQ(reassembler.Push((*exact)[0], &out),
            CdpReassembler::Status::kNeedMore);
  EXPECT_EQ(reassembler.Push((*exact)[1], &out),
            CdpReassembler::Status::kComplete);
  EXPECT_EQ(out, "12345678");
}

TEST(CdpChunkerTest, MultiMiBPayloadSplitsAndReassembles) {
  const size_t size = 3u * 1024u * 1024u + 123u;
  const std::string payload = MakePatternPayload(size);
  const auto chunks = SplitCdpPayload(/*sequence=*/42, payload);
  ASSERT_TRUE(chunks.has_value());
  EXPECT_EQ(chunks->size(), 7u);

  CdpReassembler reassembler;
  std::string out;
  for (size_t i = 0; i < chunks->size(); ++i) {
    EXPECT_EQ((*chunks)[i].sequence, 42u);
    EXPECT_EQ((*chunks)[i].total_size, size);
    EXPECT_LE((*chunks)[i].data.size(), kDefaultCdpChunkSize);
    const auto status = reassembler.Push((*chunks)[i], &out);
    if (i + 1 < chunks->size()) {
      EXPECT_EQ(status, CdpReassembler::Status::kNeedMore);
    } else {
      EXPECT_EQ(status, CdpReassembler::Status::kComplete);
    }
  }
  EXPECT_EQ(out, payload);
}

TEST(CdpChunkerTest, RejectsOversizedTotalSizeWithoutPreallocation) {
  CdpReassembler reassembler(/*max_total=*/1024);
  std::string out;

  EXPECT_EQ(reassembler.Push(CdpChunk{1, 1025, 0, "a"}, &out),
            CdpReassembler::Status::kInvalid);
  EXPECT_EQ(
      reassembler.Push(CdpChunk{1, std::numeric_limits<size_t>::max(), 0, "a"},
                       &out),
      CdpReassembler::Status::kInvalid);

  // Claiming the maximum allowed size with a single byte must not trigger
  // eager allocation; resetting cleanly abandons it.
  CdpReassembler large_reassembler;
  EXPECT_EQ(large_reassembler.Push(CdpChunk{1, kMaxCdpMessageSize, 0, "x"}, &out),
            CdpReassembler::Status::kNeedMore);
  large_reassembler.Reset();
  EXPECT_EQ(large_reassembler.Push(CdpChunk{0, 1, 0, "y"}, &out),
            CdpReassembler::Status::kComplete);
  EXPECT_EQ(out, "y");
}

TEST(CdpChunkerTest, RejectsOutOfOrderOverflowAndEmptyNonFinalChunks) {
  CdpReassembler reassembler(/*max_total=*/100);
  std::string out;

  // Non-zero offset at start.
  EXPECT_EQ(reassembler.Push(CdpChunk{1, 4, 1, "abc"}, &out),
            CdpReassembler::Status::kInvalid);
  // Empty non-final chunk at start.
  EXPECT_EQ(reassembler.Push(CdpChunk{1, 4, 0, ""}, &out),
            CdpReassembler::Status::kInvalid);
  // Initial chunk larger than total_size.
  EXPECT_EQ(reassembler.Push(CdpChunk{1, 2, 0, "abc"}, &out),
            CdpReassembler::Status::kInvalid);

  // Start valid stream, then hit gap.
  EXPECT_EQ(reassembler.Push(CdpChunk{2, 6, 0, "ab"}, &out),
            CdpReassembler::Status::kNeedMore);
  EXPECT_EQ(reassembler.Push(CdpChunk{2, 6, 3, "d"}, &out),
            CdpReassembler::Status::kInvalid);

  // Start valid stream, then hit empty non-final chunk.
  EXPECT_EQ(reassembler.Push(CdpChunk{3, 6, 0, "ab"}, &out),
            CdpReassembler::Status::kNeedMore);
  EXPECT_EQ(reassembler.Push(CdpChunk{3, 6, 2, ""}, &out),
            CdpReassembler::Status::kInvalid);

  // Start valid stream, then hit offset overflow.
  EXPECT_EQ(reassembler.Push(CdpChunk{4, 6, 0, "ab"}, &out),
            CdpReassembler::Status::kNeedMore);
  EXPECT_EQ(
      reassembler.Push(CdpChunk{4, 6, std::numeric_limits<size_t>::max(), "c"},
                       &out),
      CdpReassembler::Status::kInvalid);

  // Start valid stream, then exceed total_size.
  EXPECT_EQ(reassembler.Push(CdpChunk{5, 5, 0, "ab"}, &out),
            CdpReassembler::Status::kNeedMore);
  EXPECT_EQ(reassembler.Push(CdpChunk{5, 5, 2, "cdef"}, &out),
            CdpReassembler::Status::kInvalid);
}

TEST(CdpChunkerTest, RejectsMismatchedSequenceOrTotalSizeMidStream) {
  CdpReassembler reassembler;
  std::string out;

  EXPECT_EQ(reassembler.Push(CdpChunk{10, 6, 0, "ab"}, &out),
            CdpReassembler::Status::kNeedMore);
  EXPECT_EQ(reassembler.Push(CdpChunk{11, 6, 2, "cd"}, &out),
            CdpReassembler::Status::kInvalid);

  EXPECT_EQ(reassembler.Push(CdpChunk{12, 6, 0, "ab"}, &out),
            CdpReassembler::Status::kNeedMore);
  EXPECT_EQ(reassembler.Push(CdpChunk{12, 7, 2, "cd"}, &out),
            CdpReassembler::Status::kInvalid);

  // Recovery after invalid stream succeeds on a new valid sequence.
  EXPECT_EQ(reassembler.Push(CdpChunk{13, 3, 0, "xyz"}, &out),
            CdpReassembler::Status::kComplete);
  EXPECT_EQ(out, "xyz");
}

TEST(CdpChunkerTest, RejectsSequenceRegressionAndResetClearsState) {
  CdpReassembler reassembler;
  std::string out;

  EXPECT_EQ(reassembler.Push(CdpChunk{5, 2, 0, "ok"}, &out),
            CdpReassembler::Status::kComplete);
  EXPECT_EQ(out, "ok");

  // Duplicate and lower sequences are rejected.
  EXPECT_EQ(reassembler.Push(CdpChunk{5, 2, 0, "no"}, &out),
            CdpReassembler::Status::kInvalid);
  EXPECT_EQ(reassembler.Push(CdpChunk{4, 2, 0, "no"}, &out),
            CdpReassembler::Status::kInvalid);

  // Reset clears sequence tracking and partial buffers.
  EXPECT_EQ(reassembler.Push(CdpChunk{6, 4, 0, "ab"}, &out),
            CdpReassembler::Status::kNeedMore);
  reassembler.Reset();
  EXPECT_EQ(reassembler.Push(CdpChunk{0, 2, 0, "hi"}, &out),
            CdpReassembler::Status::kComplete);
  EXPECT_EQ(out, "hi");
}

}  // namespace
}  // namespace alloy::guest::devtools
