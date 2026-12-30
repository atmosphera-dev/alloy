// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/integration/file_access.h"

#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::integration {
namespace {

constexpr FileAccess kRead{true, false};
constexpr FileAccess kWrite{false, true};
constexpr FileAccess kBoth{true, true};
constexpr FileAccess kNeither{false, false};

TEST(GuestFileAccessTest, EveryOperationNamesWhatItNeeds) {
  for (const char* operation :
       {"read", "entries", "child-file", "child-directory"}) {
    SCOPED_TRACE(operation);
    EXPECT_EQ(kRead, RequiredFileAccess(operation, false, false));
    EXPECT_EQ(kBoth, RequiredFileAccess(operation, false, true));
  }
  for (const char* operation : {"open-write", "write", "truncate", "close",
                                "abort", "remove", "child-entry", "rename",
                                "move"}) {
    SCOPED_TRACE(operation);
    EXPECT_EQ(kWrite, RequiredFileAccess(operation, false, false));
  }
  for (const char* operation : {"stat", "compare", "resolve"}) {
    SCOPED_TRACE(operation);
    EXPECT_EQ(kNeither, RequiredFileAccess(operation, false, false));
    EXPECT_EQ(kWrite, RequiredFileAccess(operation, false, true));
  }
  EXPECT_EQ(kRead, RequiredFileAccess("permission", false, false));
  EXPECT_EQ(kWrite, RequiredFileAccess("permission", true, false));
}

TEST(GuestFileAccessTest, AnUnknownOperationIsNone) {
  for (const char* operation : {"", "erase", "READ", "read ", "file-read"}) {
    SCOPED_TRACE(operation);
    EXPECT_FALSE(RequiredFileAccess(operation, false, false));
    EXPECT_FALSE(RequiredFileAccess(operation, true, true));
  }
}

TEST(GuestFileAccessTest, OnlyAMoveChangesItsDestination) {
  EXPECT_TRUE(ChangesDestination("rename"));
  EXPECT_TRUE(ChangesDestination("move"));
  EXPECT_FALSE(ChangesDestination("resolve"));
  EXPECT_FALSE(ChangesDestination("compare"));
}

}  // namespace
}  // namespace alloy::guest::integration
