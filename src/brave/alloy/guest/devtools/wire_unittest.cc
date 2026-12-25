// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/devtools/wire.h"

#include <string>
#include <vector>

#include "brave/alloy/guest/protocol/session.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::devtools {
namespace {

TEST(GuestDevToolsWire, AttachmentRoundTripsAndRejectsMalformed) {
  EXPECT_EQ(7u, UnpackAttachment(PackAttachment(7)));
  for (const char* invalid : {"", "0", "-1", "1x", " 1", "18446744073709551616"}) {
    EXPECT_FALSE(UnpackAttachment(invalid)) << invalid;
  }
}

TEST(GuestDevToolsWire, PartKeepsEveryFieldAndBinaryData) {
  const std::string data("a\0b\n\xff", 5);
  std::string payload;
  ASSERT_TRUE(PackMessagePart({3, {9, 40, 35, data}}, &payload));
  const auto part = UnpackMessagePart(payload);
  ASSERT_TRUE(part);
  EXPECT_EQ(3u, part->attachment);
  EXPECT_EQ(9u, part->chunk.sequence);
  EXPECT_EQ(40u, part->chunk.total_size);
  EXPECT_EQ(35u, part->chunk.offset);
  EXPECT_EQ(data, part->chunk.data);
}

TEST(GuestDevToolsWire, MalformedPartsAreRejected) {
  std::string payload;
  EXPECT_FALSE(PackMessagePart({0, {1, 1, 0, "x"}}, &payload));
  EXPECT_FALSE(PackMessagePart({1, {0, 1, 0, "x"}}, &payload));
  const std::vector<std::vector<std::string>> malformed = {
      {"1", "1", "1", "0"},           {"1", "1", "1", "0", "x", "extra"},
      {"0", "1", "1", "0", "x"},      {"1", "0", "1", "0", "x"},
      {"1", "1", "-1", "0", "x"},     {"1", "1", "1", "zero", "x"},
      {"", "1", "1", "0", "x"},
  };
  for (const auto& fields : malformed) {
    ASSERT_TRUE(PackFields(fields, &payload));
    EXPECT_FALSE(UnpackMessagePart(payload)) << testing::PrintToString(fields);
  }
  EXPECT_FALSE(UnpackMessagePart("not fields"));
}

TEST(GuestDevToolsWire, MessageSplitsIntoOrderedReassemblableParts) {
  std::string message(3 * kDefaultCdpChunkSize + 17, 'm');
  message.front() = '{';
  message.back() = '}';
  const auto parts = PackMessage(2, 5, message);
  ASSERT_TRUE(parts);
  ASSERT_EQ(4u, parts->size());
  CdpReassembler reassembler;
  std::string complete;
  for (size_t i = 0; i < parts->size(); ++i) {
    EXPECT_LE((*parts)[i].size(), kMaxControlPayload);
    const auto part = UnpackMessagePart((*parts)[i]);
    ASSERT_TRUE(part);
    EXPECT_EQ(2u, part->attachment);
    EXPECT_EQ(i + 1 == parts->size() ? CdpReassembler::Status::kComplete
                                     : CdpReassembler::Status::kNeedMore,
              reassembler.Push(part->chunk, &complete));
  }
  EXPECT_EQ(message, complete);
  EXPECT_FALSE(PackMessage(2, 6, std::string(kMaxCdpMessageSize + 1, 'x')));
}

}  // namespace
}  // namespace alloy::guest::devtools
