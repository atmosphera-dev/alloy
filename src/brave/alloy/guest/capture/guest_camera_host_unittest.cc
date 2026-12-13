// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_camera_host.h"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>

#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "brave/alloy/guest/capture/guest_camera_control.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

constexpr guest::Owner kOwner{2, 3, 4, 4};
constexpr guest::Owner kOther{2, 3, 5, 5};
const VideoStreamFormat kFormat{{16, 8, VideoPixelFormat::kNv12}, 10.0f};
const VideoStreamFormat kOtherFormat{{32, 16, VideoPixelFormat::kNv12}, 10.0f};

class GuestCameraHostTest : public testing::Test {
 protected:
  GuestCameraHostTest()
      : clock_(std::make_shared<guest::media::SessionClock>()),
        host_(clock_,
              [this](std::string op, std::string payload) {
                events_.emplace_back(std::move(op), std::move(payload));
                return true;
              },
              [this](GuestCameraHost::DeliveredFrame frame) {
                frames_.push_back(std::move(frame));
              },
              [this](uint64_t stream, bool muted) {
                mutes_.emplace_back(stream, muted);
                return true;
              }) {}

  void StartStream() {
    auto reply = base::MakeRefCounted<VideoStreamStart>(
        kFormat, tasks_.GetMainThreadTaskRunner(),
        base::BindLambdaForTesting([this](VideoStreamStart::Result result) {
          start_ = std::move(result);
        }));
    host_.OnStreamStart({kOwner, "cam", kFormat, {kFormat}, 4}, reply);
    ASSERT_EQ(kCameraStart, events_.back().first);
    std::string started;
    ASSERT_TRUE(PackCameraStarted(kOwner, {kFormat, 2}, &started));
    ASSERT_TRUE(host_.Started(started));
    EXPECT_FALSE(host_.Started(started));  // Exactly one answer.
    tasks_.RunUntilIdle();
    ASSERT_TRUE(start_ && start_->has_value());
    pool_ = VideoFramePool::Create(kOwner, 2, std::vector{kFormat.frame});
    ASSERT_TRUE(pool_);
  }

  // A real sealed app slot carrying |value| in every byte.
  std::pair<std::string, base::ScopedFD> SubmitFrame(
      uint8_t value, std::optional<uint64_t> session_us = std::nullopt,
      VideoFrameFormat format = kFormat.frame) {
    const auto slot = pool_->Acquire(kFormat.frame);
    EXPECT_TRUE(slot);
    const auto layout = VideoFrameLayout::ForFormat(kFormat.frame);
    for (size_t i = 0; i < layout->plane_count; ++i) {
      std::vector<uint8_t> plane(layout->planes[i].stride * layout->planes[i].rows,
                                 value);
      EXPECT_TRUE(pool_->WritePlane(slot->credit, i, plane,
                                    layout->planes[i].stride,
                                    layout->planes[i].stride,
                                    layout->planes[i].rows));
    }
    EXPECT_EQ(VideoFramePool::SubmitResult::kAccepted, pool_->Submit(slot->credit));
    std::string payload;
    EXPECT_TRUE(PackCameraFrame(
        {slot->credit, format, session_us.value_or(clock_->Now())}, &payload));
    return {payload, pool_->DuplicateHandle(slot->credit)};
  }

  GuestCameraHost::Receipt Receipt() {
    return base::BindLambdaForTesting([this](bool ok, std::string credit) {
      receipts_.emplace_back(ok, std::move(credit));
    });
  }

  base::test::TaskEnvironment tasks_;
  std::shared_ptr<guest::media::SessionClock> clock_;
  std::vector<std::pair<std::string, std::string>> events_;
  std::vector<GuestCameraHost::DeliveredFrame> frames_;
  std::vector<std::pair<uint64_t, bool>> mutes_;
  std::vector<std::pair<bool, std::string>> receipts_;
  std::optional<VideoStreamStart::Result> start_;
  std::unique_ptr<VideoFramePool> pool_;
  GuestCameraHost host_;
};

TEST_F(GuestCameraHostTest, ForwardsRequestAndExactOwnerConsent) {
  std::optional<std::optional<std::string>> answer;
  auto consent = std::make_shared<CameraConsent>(
      std::vector<std::string>{"cam"},
      base::BindLambdaForTesting(
          [&](std::optional<std::string> id) { answer = std::move(id); }));
  host_.OnCaptureRequest({kOwner, "https://a.test", "https://a.test", true,
                          false, {"cam"}},
                         consent);
  consent.reset();
  ASSERT_EQ(1u, events_.size());
  EXPECT_EQ(kCameraRequest, events_[0].first);
  const auto request = UnpackCameraRequest(events_[0].second);
  ASSERT_TRUE(request);
  EXPECT_EQ(kOwner, request->owner);
  std::string payload;
  ASSERT_TRUE(PackCameraConsent(kOther, "cam", &payload));
  EXPECT_FALSE(host_.Consent(payload));
  EXPECT_FALSE(answer);
  ASSERT_TRUE(PackCameraConsent(kOwner, "cam", &payload));
  EXPECT_TRUE(host_.Consent(payload));
  ASSERT_TRUE(answer);
  EXPECT_EQ("cam", *answer);
  EXPECT_FALSE(host_.Consent(payload));
  // An answered request still ends exactly once, with its outcome.
  host_.OnCaptureRequestEnded(kOwner.request, CaptureRequestOutcome::kAdmitted,
                              CaptureEndReason::kDocumentEnded);
  host_.OnCaptureRequestEnded(kOwner.request, CaptureRequestOutcome::kAdmitted,
                              CaptureEndReason::kDocumentEnded);
  ASSERT_EQ(2u, events_.size());
  EXPECT_EQ(kCameraRequestEnded, events_[1].first);
  EXPECT_EQ(CaptureRequestOutcome::kAdmitted,
            UnpackCameraRequestEnd(events_[1].second)->outcome);
}

TEST_F(GuestCameraHostTest, UnansweredRequestEndsWithItsReason) {
  std::optional<std::optional<std::string>> answer;
  host_.OnCaptureRequest(
      {kOwner, "o", "e", true, false, {"cam"}},
      std::make_shared<CameraConsent>(
          std::vector<std::string>{"cam"},
          base::BindLambdaForTesting(
              [&](std::optional<std::string> id) { answer = std::move(id); })));
  host_.OnCaptureRequestEnded(kOwner.request, CaptureRequestOutcome::kCancelled,
                              CaptureEndReason::kDocumentEnded);
  ASSERT_EQ(2u, events_.size());
  const auto ended = UnpackCameraRequestEnd(events_[1].second);
  ASSERT_TRUE(ended);
  EXPECT_EQ(CaptureRequestOutcome::kCancelled, ended->outcome);
  EXPECT_EQ(CaptureEndReason::kDocumentEnded, ended->reason);
  EXPECT_FALSE(answer);  // The cancelled consent never answers.
  std::string payload;
  ASSERT_TRUE(PackCameraConsent(kOwner, "cam", &payload));
  EXPECT_FALSE(host_.Consent(payload));
}

TEST_F(GuestCameraHostTest, DeliversSealedSlotAndReturnsCreditAfterRelease) {
  StartStream();
  auto [payload, fd] = SubmitFrame(7);
  host_.Frame(payload, std::move(fd), Receipt());
  ASSERT_EQ(1u, frames_.size());
  EXPECT_EQ(kOwner.generation, frames_[0].stream_id);
  EXPECT_EQ(kFormat.frame, frames_[0].format);
  ASSERT_FALSE(frames_[0].bytes.empty());
  EXPECT_TRUE(std::ranges::all_of(frames_[0].bytes,
                                  [](uint8_t b) { return b == 7; }));
  EXPECT_TRUE(receipts_.empty());
  std::move(frames_[0].release).Run();
  ASSERT_EQ(1u, receipts_.size());
  EXPECT_TRUE(receipts_[0].first);
  const auto credit = UnpackCameraCredit(receipts_[0].second);
  ASSERT_TRUE(credit);
  EXPECT_TRUE(pool_->Release(*credit));
}

TEST_F(GuestCameraHostTest, RefusesReplayForeignFormatUnsealedAndEarlyFrames) {
  pool_ = VideoFramePool::Create(kOwner, 2, std::vector{kFormat.frame});
  {
    auto [payload, fd] = SubmitFrame(1);
    host_.Frame(payload, std::move(fd), Receipt());  // Not started yet.
  }
  StartStream();
  auto [first, first_fd] = SubmitFrame(1);
  base::ScopedFD replay_fd(dup(first_fd.get()));
  host_.Frame(first, std::move(first_fd), Receipt());
  host_.Frame(first, std::move(replay_fd), Receipt());  // Same token again.
  ASSERT_EQ(1u, frames_.size());
  std::move(frames_[0].release).Run();
  ASSERT_TRUE(pool_->Release(*UnpackCameraCredit(receipts_.back().second)));
  {
    auto [payload, fd] = SubmitFrame(2, std::nullopt, kOtherFormat.frame);
    host_.Frame(payload, std::move(fd), Receipt());
  }
  {
    auto [payload, fd] = SubmitFrame(3);
    base::ScopedFD plain(memfd_create("plain", MFD_CLOEXEC));
    ASSERT_EQ(0, ftruncate(plain.get(), 4096));
    host_.Frame(payload, std::move(plain), Receipt());
  }
  EXPECT_EQ(1u, frames_.size());
  ASSERT_EQ(5u, receipts_.size());
  EXPECT_EQ(std::vector<bool>({false, false, true, false, false}),
            [&] {
              std::vector<bool> ok;
              for (const auto& r : receipts_) ok.push_back(r.first);
              return ok;
            }());
}

TEST_F(GuestCameraHostTest, EndingStopsAdmissionButInFlightFramesStillRelease) {
  StartStream();
  auto [payload, fd] = SubmitFrame(9);
  host_.Frame(payload, std::move(fd), Receipt());
  ASSERT_EQ(1u, frames_.size());
  std::string mute;
  ASSERT_TRUE(PackCameraMute(kOwner, true, &mute));
  EXPECT_TRUE(host_.Mute(mute));
  EXPECT_EQ((std::vector<std::pair<uint64_t, bool>>{{kOwner.generation, true}}),
            mutes_);
  host_.OnStreamEnded(kOwner.generation, CaptureEndReason::kTrackStopped);
  ASSERT_EQ(kCameraEnd, events_.back().first);
  EXPECT_EQ(CaptureEndReason::kTrackStopped,
            UnpackCameraEnd(events_.back().second)->reason);
  EXPECT_FALSE(host_.Mute(mute));
  auto [late, late_fd] = SubmitFrame(10);
  host_.Frame(late, std::move(late_fd), Receipt());
  EXPECT_EQ(1u, frames_.size());
  std::move(frames_[0].release).Run();
  ASSERT_EQ(2u, receipts_.size());
  EXPECT_FALSE(receipts_[0].first);
  EXPECT_TRUE(receipts_[1].first);
}

TEST_F(GuestCameraHostTest, MapsOnlyFullySealedSlotsOfSufficientSize) {
  pool_ = VideoFramePool::Create(kOwner, 2, std::vector{kFormat.frame});
  auto [payload, fd] = SubmitFrame(4);
  const auto layout = VideoFrameLayout::ForFormat(kFormat.frame);
  EXPECT_TRUE(SealedFrameMapping::Map(fd, layout->bytes));
  EXPECT_FALSE(SealedFrameMapping::Map(fd, layout->bytes * 64));
  EXPECT_FALSE(SealedFrameMapping::Map(fd, 0));
  base::ScopedFD plain(memfd_create("plain", MFD_CLOEXEC | MFD_ALLOW_SEALING));
  ASSERT_EQ(0, ftruncate(plain.get(), layout->bytes));
  EXPECT_FALSE(SealedFrameMapping::Map(plain, layout->bytes));
  EXPECT_FALSE(SealedFrameMapping::Map(base::ScopedFD(), layout->bytes));
}

}  // namespace
}  // namespace alloy::capture
