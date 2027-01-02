// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/app_network/app_answer.h"

#include <optional>

#include "services/network/public/cpp/resource_request.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/gurl.h"
#include "url/origin.h"

namespace alloy {
namespace {

using network::mojom::FetchResponseType;
using network::mojom::RequestMode;

constexpr char kOwn[] = "https://own.test/picture";
constexpr char kOther[] = "https://other.test/picture";

network::ResourceRequest Request(const char* url,
                                 RequestMode mode,
                                 std::optional<url::Origin> origin = url::Origin::Create(GURL(kOwn))) {
  network::ResourceRequest request;
  request.url = GURL(url);
  request.mode = mode;
  request.request_initiator = origin;
  return request;
}

TEST(AppAnswerTest, APageReadsOnlyItsOwnOriginWithoutCors) {
  EXPECT_EQ(FetchResponseType::kBasic,
            ResponseTainting(Request(kOwn, RequestMode::kNoCors), false, false));
  EXPECT_EQ(FetchResponseType::kOpaque,
            ResponseTainting(Request(kOther, RequestMode::kNoCors), false, false));
  // A page in a sandbox has an origin that is nobody's, not even that of its own address.
  const url::Origin sandboxed = url::Origin::Create(GURL(kOwn)).DeriveNewOpaqueOrigin();
  EXPECT_EQ(FetchResponseType::kOpaque,
            ResponseTainting(Request(kOwn, RequestMode::kNoCors, sandboxed), false, false));
}

TEST(AppAnswerTest, ARequestWithCorsIsMarkedAsOne) {
  EXPECT_EQ(FetchResponseType::kCors,
            ResponseTainting(Request(kOther, RequestMode::kCors), false, false));
  EXPECT_EQ(FetchResponseType::kBasic,
            ResponseTainting(Request(kOwn, RequestMode::kCors), false, false));
}

TEST(AppAnswerTest, WhatTheAppAllowsIsLikeTheOwnOrigin) {
  EXPECT_EQ(FetchResponseType::kBasic,
            ResponseTainting(Request(kOther, RequestMode::kNoCors), false, true));
  EXPECT_EQ(FetchResponseType::kBasic,
            ResponseTainting(Request(kOther, RequestMode::kCors), false, true));
}

TEST(AppAnswerTest, NavigationsAndRequestsOfNobodyAreNotMarked) {
  EXPECT_EQ(FetchResponseType::kBasic,
            ResponseTainting(Request(kOther, RequestMode::kNavigate), false, false));
  EXPECT_EQ(FetchResponseType::kBasic,
            ResponseTainting(Request(kOther, RequestMode::kNoCors, std::nullopt), false, false));
}

TEST(AppAnswerTest, ARedirectBetweenForeignOriginsTaints) {
  const auto own = Request(kOwn, RequestMode::kNoCors);
  const auto other = Request(kOther, RequestMode::kNoCors);
  EXPECT_FALSE(RedirectTaintsOrigin(own, GURL(kOther)));
  EXPECT_FALSE(RedirectTaintsOrigin(other, GURL("https://other.test/next")));
  EXPECT_TRUE(RedirectTaintsOrigin(other, GURL(kOwn)));
  EXPECT_FALSE(RedirectTaintsOrigin(Request(kOther, RequestMode::kNoCors, std::nullopt), GURL(kOwn)));
  // Back at the own origin, or at an allowed one, the answer stays closed.
  EXPECT_EQ(FetchResponseType::kOpaque, ResponseTainting(own, true, false));
  EXPECT_EQ(FetchResponseType::kOpaque, ResponseTainting(other, true, true));
}

}  // namespace
}  // namespace alloy
