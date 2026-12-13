// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_display_host.h"

#include <optional>
#include <utility>
#include <vector>

#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "brave/alloy/guest/capture/guest_camera_control.h"
#include "brave/alloy/guest/capture/guest_display_control.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

constexpr guest::Owner kOwner{2, 3, 6, 6};
const DisplaySource kScreen{"node-1", "Screen", DisplaySurface::kMonitor};
const VideoStreamFormat kInitial{{16, 8, VideoPixelFormat::kArgb8888}, 10.0f};
constexpr VideoFrameFormat kSmall{16, 8, VideoPixelFormat::kArgb8888};
constexpr VideoFrameFormat kLarge{32, 16, VideoPixelFormat::kNv12};

class GuestDisplayHostTest : public testing::Test {
 protected:
  GuestDisplayHostTest()
      : clock_(std::make_shared<guest::media::SessionClock>()),
        host_(
            clock_,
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
            },
            [this](uint64_t stream) {
              stops_.push_back(stream);
              return true;
            },
            [this](uint64_t stream) {
              errors_.push_back(stream);
              return true;
            }) {}

  void StartStream() {
    auto reply = base::MakeRefCounted<VideoStreamStart>(
        std::nullopt, tasks_.GetMainThreadTaskRunner(),
        base::BindLambdaForTesting([this](VideoStreamStart::Result result) {
          start_ = std::move(result);
        }));
    host_.OnVideoStreamStart({kOwner, kScreen, 5}, reply);
    ASSERT_EQ(kDisplayStart, events_.back().first);
    EXPECT_EQ(kScreen, UnpackDisplayStart(events_.back().second)->source);
    std::string payload;
    ASSERT_TRUE(PackDisplayOwner(kOwner, &payload));
    EXPECT_FALSE(host_.Stop(payload));  // Not started yet.
    ASSERT_TRUE(PackCameraStarted(kOwner, {kInitial, 2}, &payload));
    ASSERT_TRUE(host_.Started(payload));
    EXPECT_FALSE(host_.Started(payload));
    tasks_.RunUntilIdle();
    ASSERT_TRUE(start_ && start_->has_value());
    pool_ = VideoFramePool::CreateForDisplay(kOwner, 2);
    ASSERT_TRUE(pool_);
  }

  std::pair<std::string, base::ScopedFD> SubmitFrame(VideoFrameFormat format,
                                                     uint8_t value) {
    const auto slot = pool_->Acquire(format);
    EXPECT_TRUE(slot);
    const auto layout = VideoFrameLayout::ForFormat(format);
    for (size_t i = 0; i < layout->plane_count; ++i) {
      std::vector<uint8_t> plane(
          layout->planes[i].stride * layout->planes[i].rows, value);
      EXPECT_TRUE(pool_->WritePlane(slot->credit, i, plane,
                                    layout->planes[i].stride,
                                    layout->planes[i].stride,
                                    layout->planes[i].rows));
    }
    EXPECT_EQ(VideoFramePool::SubmitResult::kAccepted,
              pool_->Submit(slot->credit));
    std::string payload;
    EXPECT_TRUE(PackCameraFrame({slot->credit, format, clock_->Now()}, &payload));
    return {payload, pool_->DuplicateHandle(slot->credit)};
  }

  GuestDisplayHost::Receipt Receipt() {
    return base::BindLambdaForTesting([this](bool ok, std::string credit) {
      receipts_.emplace_back(ok, std::move(credit));
    });
  }

  base::test::TaskEnvironment tasks_;
  std::shared_ptr<guest::media::SessionClock> clock_;
  std::vector<std::pair<std::string, std::string>> events_;
  std::vector<GuestCameraHost::DeliveredFrame> frames_;
  std::vector<std::pair<uint64_t, bool>> mutes_;
  std::vector<uint64_t> stops_;
  std::vector<uint64_t> errors_;
  std::vector<std::pair<bool, std::string>> receipts_;
  std::optional<VideoStreamStart::Result> start_;
  std::unique_ptr<VideoFramePool> pool_;
  GuestDisplayHost host_;
};

TEST_F(GuestDisplayHostTest, ForwardsRequestAndExactOwnerSelection) {
  std::optional<std::optional<DisplaySelection>> answer;
  auto consent = std::make_shared<DisplayConsent>(
      false, base::BindLambdaForTesting([&](std::optional<DisplaySelection> s) {
        answer = std::move(s);
      }));
  DisplayRequestInfo info;
  info.owner = kOwner;
  info.origin = info.embedding_origin = "https://a.test";
  host_.OnCaptureRequest(info, consent);
  consent.reset();
  ASSERT_EQ(kDisplayRequest, events_.back().first);
  std::string payload;
  auto other = kOwner;
  ++other.generation;
  ASSERT_TRUE(PackDisplayConsent(other, DisplaySelection{kScreen, false}, &payload));
  EXPECT_FALSE(host_.Consent(payload));
  // Audio isn't allowed here: refused, and the request stays answerable.
  ASSERT_TRUE(PackDisplayConsent(kOwner, DisplaySelection{kScreen, true}, &payload));
  EXPECT_FALSE(host_.Consent(payload));
  EXPECT_FALSE(answer);
  ASSERT_TRUE(PackDisplayConsent(kOwner, DisplaySelection{kScreen, false}, &payload));
  EXPECT_TRUE(host_.Consent(payload));
  EXPECT_FALSE(host_.Consent(payload));
  ASSERT_TRUE(answer && *answer);
  EXPECT_EQ(kScreen, (*answer)->source);
  host_.OnCaptureRequestEnded(kOwner.request, CaptureRequestOutcome::kAdmitted,
                              CaptureEndReason::kDocumentEnded);
  EXPECT_EQ(kDisplayRequestEnded, events_.back().first);
}

TEST_F(GuestDisplayHostTest, FramesChangeSizeAndFormatAndReturnTheirCredit) {
  StartStream();
  auto [small, small_fd] = SubmitFrame(kSmall, 1);
  host_.Frame(small, std::move(small_fd), Receipt());
  auto [large, large_fd] = SubmitFrame(kLarge, 2);
  host_.Frame(large, std::move(large_fd), Receipt());
  ASSERT_EQ(2u, frames_.size());
  EXPECT_EQ(kSmall, frames_[0].format);
  EXPECT_EQ(kLarge, frames_[1].format);
  EXPECT_EQ(2u, frames_[1].bytes[0]);
  EXPECT_TRUE(receipts_.empty());
  std::move(frames_[0].release).Run();
  ASSERT_EQ(1u, receipts_.size());
  EXPECT_TRUE(receipts_[0].first);
  // A replayed frame (same token) is refused at once.
  host_.Frame(small, base::ScopedFD(), Receipt());
  EXPECT_FALSE(receipts_.back().first);
}

TEST_F(GuestDisplayHostTest, RefreshStopAndDeviceErrorNameTheExactStream) {
  StartStream();
  host_.OnRefreshRequested(kOwner.generation);
  ASSERT_EQ(kDisplayRefresh, events_.back().first);
  EXPECT_EQ(kOwner, UnpackDisplayOwner(events_.back().second));
  std::string payload;
  ASSERT_TRUE(PackCameraMute(kOwner, true, &payload));
  EXPECT_TRUE(host_.Mute(payload));
  ASSERT_TRUE(PackDisplayOwner(kOwner, &payload));
  EXPECT_TRUE(host_.Stop(payload));
  EXPECT_TRUE(host_.DeviceError(payload));
  EXPECT_EQ(std::vector<uint64_t>{kOwner.generation}, stops_);
  EXPECT_EQ(std::vector<uint64_t>{kOwner.generation}, errors_);
  host_.OnStreamEnded(kOwner.generation, CaptureEndReason::kRevoked);
  EXPECT_EQ(kDisplayEnd, events_.back().first);
  EXPECT_EQ(CaptureEndReason::kRevoked,
            UnpackCameraEnd(events_.back().second)->reason);
  EXPECT_FALSE(host_.Stop(payload));
  host_.OnRefreshRequested(kOwner.generation);
  EXPECT_EQ(kDisplayEnd, events_.back().first);
  host_.OnUnbound();
  EXPECT_EQ(kDisplayUnbound, events_.back().first);
}

}  // namespace
}  // namespace alloy::capture
