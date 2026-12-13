// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/capture_view_owner.h"

#include <string>
#include <vector>

#include "base/functional/bind.h"
#include "base/test/bind.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

TEST(CaptureViewOwner, CloseViewNotifiesOnceBeforeDocumentRetirement) {
  CaptureViewOwner owner(1, std::make_shared<guest::ViewReferee>(1));
  const auto document = owner.OpenDocument();
  std::vector<std::string> events;
  auto closed = owner.ObserveViewClosed(
      base::BindLambdaForTesting([&] { events.push_back("closed"); }));
  auto retired = owner.ObserveDocumentRetirement(base::BindLambdaForTesting(
      [&](CaptureViewOwner::Document) { events.push_back("retired"); }));

  owner.CloseView();
  owner.CloseView();
  EXPECT_FALSE(owner.Admit(document, [](auto) {}));
  owner.RetireDocument(document);

  EXPECT_EQ((std::vector<std::string>{"closed", "retired"}), events);
}

}  // namespace
}  // namespace alloy::capture
