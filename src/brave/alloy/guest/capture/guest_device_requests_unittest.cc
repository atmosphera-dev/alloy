// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_device_requests.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/test/bind.h"
#include "brave/alloy/guest/capture/guest_camera_control.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

constexpr guest::Owner kOwner{2, 3, 4, 4};
constexpr guest::Owner kOther{2, 3, 5, 5};

class GuestDeviceRequestsTest : public testing::Test {
 protected:
  std::shared_ptr<DeviceConsent> Consent(std::vector<std::string> microphones,
                                         std::vector<std::string> cameras) {
    return std::make_shared<DeviceConsent>(
        std::move(microphones), std::move(cameras),
        base::BindLambdaForTesting([this](std::optional<DeviceSelection> value) {
          answer_ = std::move(value);
        }));
  }

  bool Answer(guest::Owner owner, DeviceSelection selection) {
    std::string payload;
    return PackDeviceConsent(owner, selection, &payload) &&
           requests_.Consent(payload);
  }

  std::vector<std::pair<std::string, std::string>> events_;
  GuestDeviceRequests requests_{[this](std::string op, std::string payload) {
    events_.emplace_back(std::move(op), std::move(payload));
    return true;
  }};
  std::optional<std::optional<DeviceSelection>> answer_;
};

TEST(GuestDeviceControlTest, RequestAndConsentRoundTrip) {
  DeviceRequestInfo info;
  info.owner = kOwner;
  info.origin = "https://a.test";
  info.embedding_origin = "https://b.test";
  info.main_frame = true;
  info.microphones = {"mic"};
  info.cameras = {"cam", "cam2"};
  std::string payload;
  ASSERT_TRUE(PackDeviceRequest(info, &payload));
  const auto request = UnpackDeviceRequest(payload);
  ASSERT_TRUE(request);
  EXPECT_EQ(kOwner, request->owner);
  EXPECT_EQ("https://b.test", request->embedding_origin);
  EXPECT_TRUE(request->main_frame);
  EXPECT_FALSE(request->user_gesture);
  EXPECT_EQ(info.microphones, request->microphones);
  EXPECT_EQ(info.cameras, request->cameras);
  info.microphones.clear();
  info.cameras.clear();
  EXPECT_FALSE(PackDeviceRequest(info, &payload));

  ASSERT_TRUE(PackDeviceConsent(kOwner, {"mic", "cam"}, &payload));
  const auto consent = UnpackDeviceConsent(payload);
  ASSERT_TRUE(consent);
  EXPECT_EQ(kOwner, consent->first);
  EXPECT_EQ((DeviceSelection{"mic", "cam"}), consent->second);
}

TEST_F(GuestDeviceRequestsTest, ForwardsRequestAndExactOwnerConsent) {
  DeviceRequestInfo info;
  info.owner = kOwner;
  info.origin = info.embedding_origin = "https://a.test";
  info.cameras = {"cam"};
  auto consent = Consent({}, {"cam"});
  requests_.Forward(info, consent);
  consent.reset();
  ASSERT_EQ(1u, events_.size());
  EXPECT_EQ(kDeviceRequest, events_[0].first);
  const auto request = UnpackDeviceRequest(events_[0].second);
  ASSERT_TRUE(request);
  EXPECT_EQ(kOwner, request->owner);
  EXPECT_FALSE(Answer(kOther, {"", "cam"}));
  EXPECT_FALSE(answer_);
  EXPECT_TRUE(Answer(kOwner, {"", "cam"}));
  ASSERT_TRUE(answer_ && *answer_);
  EXPECT_EQ("cam", (*answer_)->camera);
  EXPECT_FALSE(Answer(kOwner, {"", "cam"}));
  // An answered request still ends exactly once, with its outcome.
  requests_.Ended(kOwner.request, CaptureRequestOutcome::kAdmitted,
                  CaptureEndReason::kDocumentEnded);
  requests_.Ended(kOwner.request, CaptureRequestOutcome::kAdmitted,
                  CaptureEndReason::kDocumentEnded);
  ASSERT_EQ(2u, events_.size());
  EXPECT_EQ(kDeviceRequestEnded, events_[1].first);
  EXPECT_EQ(CaptureRequestOutcome::kAdmitted,
            UnpackCameraRequestEnd(events_[1].second)->outcome);
}

// v3 section 3, row 3: a mixed request is answered with both or denied; a
// partial answer leaves it pending.
TEST_F(GuestDeviceRequestsTest, MixedConsentNeedsBothOrDenies) {
  DeviceRequestInfo info;
  info.owner = kOwner;
  info.microphones = {"mic"};
  info.cameras = {"cam"};
  requests_.Forward(info, Consent({"mic"}, {"cam"}));
  EXPECT_FALSE(Answer(kOwner, {"mic", ""}));
  EXPECT_FALSE(Answer(kOwner, {"", "cam"}));
  EXPECT_FALSE(answer_);
  EXPECT_TRUE(Answer(kOwner, {"", ""}));  // A denial.
  ASSERT_TRUE(answer_);
  EXPECT_FALSE(*answer_);
  EXPECT_FALSE(Answer(kOwner, {"mic", "cam"}));
}

TEST_F(GuestDeviceRequestsTest, UnansweredRequestEndsWithItsReason) {
  DeviceRequestInfo info;
  info.owner = kOwner;
  info.microphones = {"mic"};
  requests_.Forward(info, Consent({"mic"}, {}));
  requests_.Ended(kOwner.request, CaptureRequestOutcome::kCancelled,
                  CaptureEndReason::kDocumentEnded);
  ASSERT_EQ(2u, events_.size());
  const auto ended = UnpackCameraRequestEnd(events_[1].second);
  ASSERT_TRUE(ended);
  EXPECT_EQ(CaptureRequestOutcome::kCancelled, ended->outcome);
  EXPECT_EQ(CaptureEndReason::kDocumentEnded, ended->reason);
  EXPECT_FALSE(answer_);  // The cancelled consent never answers.
  EXPECT_FALSE(Answer(kOwner, {"mic", ""}));
}

}  // namespace
}  // namespace alloy::capture
