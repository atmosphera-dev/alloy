// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/cookies/alloy_cookie_changes.h"

#include <optional>
#include <string>

#include "base/strings/string_number_conversions.h"
#include "base/time/time.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/gurl.h"

namespace net {
namespace {

using enum AlloyCookieOperation;

CanonicalCookie Cookie(const std::string& name, const std::string& value,
                       const char* url = "https://alpha.test/") {
  const auto now = base::Time::Now();
  return *CanonicalCookie::CreateSanitizedCookie(GURL(url), name, value, "", "/", now,
      now + base::Days(1), now, /*secure=*/true, /*http_only=*/true, CookieSameSite::LAX_MODE,
      COOKIE_PRIORITY_DEFAULT, std::nullopt, /*status=*/nullptr);
}
std::string Text(const AlloyCookieChanges& changes) {
  std::string text;
  for (const auto& [operation, cookie] : changes)
    text += (operation == kAdd ? "+" : operation == kDelete ? "-" : "t") + cookie.Name() + cookie.Value() + " ";
  return text;
}

TEST(AlloyCookieChangesTest, OnlyTheLastStateOfACookieIsKept) {
  const auto one = Cookie("one", "1"), other = Cookie("other", "2");
  AlloyCookieChanges changes;
  for (int i = 0; i < 100; ++i) {
    KeepLastAlloyCookieState(changes, 0, kDelete, one);
    KeepLastAlloyCookieState(changes, 0, kAdd, Cookie("one", base::NumberToString(i)));
    KeepLastAlloyCookieState(changes, 0, kUpdateAccessTime, one);
    KeepLastAlloyCookieState(changes, 0, kAdd, other);
  }
  EXPECT_EQ("+one99 tone1 +other2 ", Text(changes));
  KeepLastAlloyCookieState(changes, 0, kDelete, one);
  EXPECT_EQ("+other2 -one1 ", Text(changes));
  // What a running save covers stays, and newer changes come after it.
  KeepLastAlloyCookieState(changes, 1, kDelete, other);
  KeepLastAlloyCookieState(changes, 1, kAdd, one);
  EXPECT_EQ("+other2 -other2 +one1 ", Text(changes));
  EXPECT_EQ("+one1 -other2 ", Text(AlloyCookieEndState(changes)));
}

TEST(AlloyCookieChangesTest, TheEndStateIsSafeToStopInAfterAnyChange) {
  const auto old = Cookie("a", "1"), renewed = Cookie("a", "2");
  const auto moved = Cookie("a", "3", "https://alpha.test:8443/");
  EXPECT_EQ("", Text(AlloyCookieEndState({})));
  // A renewal, and one whose cookie has another row.
  EXPECT_EQ("+a2 ", Text(AlloyCookieEndState({{kDelete, old}, {kAdd, renewed}})));
  EXPECT_EQ("+a3 -a1 ", Text(AlloyCookieEndState({{kDelete, old}, {kAdd, moved}})));
  // Moved, and then renewed again before anything was sent.
  EXPECT_EQ("+a2 -a3 ", Text(AlloyCookieEndState(
      {{kDelete, old}, {kAdd, moved}, {kDelete, moved}, {kAdd, renewed}})));
  // A row of an earlier task may exist, so the deletion stays.
  EXPECT_EQ("-a2 ", Text(AlloyCookieEndState({{kAdd, renewed}, {kDelete, renewed}})));
  EXPECT_EQ("+a2 ta2 ", Text(AlloyCookieEndState(
      {{kUpdateAccessTime, old}, {kDelete, old}, {kAdd, renewed}, {kUpdateAccessTime, old},
       {kUpdateAccessTime, renewed}})));
  // Within a kind the order stays.
  EXPECT_EQ("+y1 +b1 tx1 -z1 -c1 ", Text(AlloyCookieEndState(
      {{kDelete, Cookie("z", "1")}, {kUpdateAccessTime, Cookie("x", "1")}, {kAdd, Cookie("y", "1")},
       {kDelete, Cookie("c", "1")}, {kAdd, Cookie("b", "1")}})));
}

}  // namespace
}  // namespace net
