// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_display_host.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <atomic>
#include <new>
#include <optional>
#include <utility>
#include <vector>

#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "brave/alloy/guest/capture/guest_camera_control.h"
#include "brave/alloy/guest/capture/guest_display_control.h"
#include "brave/alloy/guest/capture/native_audio_input.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

constexpr guest::Owner kOwner{2, 3, 6, 6};
constexpr guest::Owner kAudio{2, 3, 6, 7};
const DisplaySource kScreen{"node-1", "Screen", DisplaySurface::kMonitor};
const VideoStreamFormat kInitial{{16, 8, VideoPixelFormat::kArgb8888}, 10.0f};
constexpr VideoFrameFormat kSmall{16, 8, VideoPixelFormat::kArgb8888};
constexpr VideoFrameFormat kLarge{32, 16, VideoPixelFormat::kNv12};

class GuestDisplayHostTest : public testing::Test {
 protected:
  GuestDisplayHostTest()
      : clock_(std::make_shared<guest::media::SessionClock>()),
        host_(clock_,
              [this](std::string op, std::string payload) {
                events_.emplace_back(std::move(op), std::move(payload));
                return true;
              },
              {[this](GuestCameraHost::DeliveredFrame frame) {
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
               },
               [this](uint64_t stream, MicrophonePacket packet) {
                 audio_.emplace_back(stream, std::move(packet));
                 return true;
               },
               [this](uint64_t stream) {
                 faults_.push_back(stream);
                 return true;
               },
               [this](const guest::ViewReferee::CaptureTerminal& record) {
                 terminals_.push_back(record);
               }}) {}

  // A pending display audio start of kAudio, answered by the test.
  void StartAudio() {
    audio_reply_ = base::MakeRefCounted<AudioStreamStart>(
        tasks_.GetMainThreadTaskRunner(),
        base::BindLambdaForTesting([this](AudioStreamStart::Result result) {
          audio_start_ = std::move(result);
        }));
    host_.OnAudioStreamStart(
        {kAudio, kScreen, 5, DisplayStreamKind::kAudio}, audio_reply_);
  }

  // The app's ring, mapped by the guest with its Started settings.
  bool SendRing(AudioStartSettings settings) {
    ring_ = std::make_unique<GuestMicrophoneRing>(
        kAudio, guest::media::ClockSample{0, 0, 1});
    EXPECT_TRUE(ring_->Configure(settings.channels, settings.capacity));
    std::string payload;
    EXPECT_TRUE(PackDisplayAudioRing(kAudio, settings, &payload));
    return host_.AudioRing(payload, ring_->DuplicateRing());
  }

  MicrophonePacket Pcm(float level, int at_ms) {
    MicrophonePacket packet;
    packet.planar_pcm.assign(2 * kMicrophonePacketFrames, level);
    packet.first_sample = base::TimeTicks() + base::Milliseconds(1000 + at_ms);
    return packet;
  }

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
  std::vector<std::pair<uint64_t, MicrophonePacket>> audio_;
  std::vector<uint64_t> faults_;
  std::vector<guest::ViewReferee::CaptureTerminal> terminals_;
  std::optional<VideoStreamStart::Result> start_;
  std::unique_ptr<VideoFramePool> pool_;
  scoped_refptr<AudioStreamStart> audio_reply_;
  std::optional<AudioStreamStart::Result> audio_start_;
  std::unique_ptr<GuestMicrophoneRing> ring_;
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

TEST_F(GuestDisplayHostTest, AudioStartIsAnsweredOnceByTheAppsRing) {
  StartAudio();
  ASSERT_FALSE(events_.empty());
  ASSERT_EQ(kDisplayAudioStart, events_.back().first);
  const auto start = UnpackDisplayStart(events_.back().second);
  ASSERT_TRUE(start);
  EXPECT_EQ(kAudio, start->owner);
  EXPECT_EQ(kScreen, start->source);
  std::string payload;
  ASSERT_TRUE(PackDisplayOwner(kAudio, &payload));
  EXPECT_FALSE(host_.Stop(payload));  // Not started yet.
  // The video Started payload doesn't answer an audio start.
  ASSERT_TRUE(PackCameraStarted(kAudio, {kInitial, 2}, &payload));
  EXPECT_FALSE(host_.Started(payload));
  EXPECT_TRUE(SendRing({2, 16}));
  EXPECT_FALSE(SendRing({2, 16}));  // Once.
  tasks_.RunUntilIdle();
  ASSERT_TRUE(audio_start_ && audio_start_->has_value());
  EXPECT_EQ((AudioStartSettings{2, 16}), audio_start_->value());
  ASSERT_TRUE(PackDisplayOwner(kAudio, &payload));
  EXPECT_TRUE(host_.Stop(payload));
  EXPECT_TRUE(host_.DeviceError(payload));
  EXPECT_EQ(std::vector<uint64_t>{kAudio.generation}, stops_);
  EXPECT_EQ(std::vector<uint64_t>{kAudio.generation}, errors_);
  // Clarification 3: a started audio stream takes the app's mute too.
  ASSERT_TRUE(PackCameraMute(kAudio, true, &payload));
  EXPECT_TRUE(host_.Mute(payload));
  EXPECT_EQ((std::vector<std::pair<uint64_t, bool>>{{kAudio.generation, true}}),
            mutes_);
}

TEST_F(GuestDisplayHostTest, AnUnmappableRingFailsTheAudioStart) {
  StartAudio();
  std::string payload;
  ASSERT_TRUE(PackDisplayAudioRing(kAudio, {2, 8}, &payload));
  EXPECT_FALSE(host_.AudioRing(payload, base::ScopedFD()));
  tasks_.RunUntilIdle();
  ASSERT_TRUE(audio_start_);
  EXPECT_EQ(CaptureStartFailure::kError, audio_start_->error());
}

TEST_F(GuestDisplayHostTest, AppFailAnswersAPendingAudioStart) {
  StartAudio();
  std::string payload;
  ASSERT_TRUE(PackCameraFail(kAudio, CaptureStartFailure::kNotFound, &payload));
  EXPECT_TRUE(host_.Fail(payload));
  EXPECT_FALSE(host_.Fail(payload));
  tasks_.RunUntilIdle();
  ASSERT_TRUE(audio_start_);
  EXPECT_EQ(CaptureStartFailure::kNotFound, audio_start_->error());
  EXPECT_FALSE(SendRing({2, 8}));
}

TEST_F(GuestDisplayHostTest, AudioPacketsArriveInOrderAndReturnTheirCredit) {
  StartAudio();
  ASSERT_TRUE(SendRing({2, 8}));
  for (int i = 1; i <= 3; ++i) {
    const auto credit = ring_->Write(Pcm(0.1f * i, 10 * i));
    ASSERT_TRUE(credit);
    std::string payload, receipt;
    ASSERT_TRUE(PackGuestMicrophoneCredit(*credit, &payload));
    ASSERT_TRUE(host_.AudioPacket(payload, &receipt));
    EXPECT_EQ(payload, receipt);
    EXPECT_FALSE(host_.AudioPacket(payload, &receipt));  // Replay.
  }
  ASSERT_EQ(3u, audio_.size());
  for (int i = 0; i < 3; ++i) {
    EXPECT_EQ(kAudio.generation, audio_[i].first);
    EXPECT_FLOAT_EQ(0.1f * (i + 1), audio_[i].second.planar_pcm.front());
    EXPECT_EQ(2u * kMicrophonePacketFrames, audio_[i].second.planar_pcm.size());
  }
  EXPECT_LT(audio_[0].second.first_sample, audio_[1].second.first_sample);
  // A packet for another stream is refused.
  std::string other;
  ASSERT_TRUE(PackGuestMicrophoneCredit({kOwner, 4}, &other));
  std::string receipt;
  EXPECT_FALSE(host_.AudioPacket(other, &receipt));
  EXPECT_TRUE(faults_.empty());
  // After the end, nothing more is read.
  host_.OnStreamEnded(kAudio.generation, CaptureEndReason::kTrackStopped);
  EXPECT_EQ(kDisplayEnd, events_.back().first);
  const auto credit = ring_->Write(Pcm(0.4f, 40));
  ASSERT_TRUE(credit);
  std::string payload;
  ASSERT_TRUE(PackGuestMicrophoneCredit(*credit, &payload));
  EXPECT_FALSE(host_.AudioPacket(payload, &receipt));
  EXPECT_EQ(3u, audio_.size());
}

// 2A (k), (n), (o) for display audio: one terminal record at the end. A
// clean stop counts what the app committed by then, read or not, and the
// ingress results; a closed view counts only what was received.
TEST_F(GuestDisplayHostTest, AudioEndHandsOverOneTerminalRecord) {
  for (const auto reason :
       {CaptureEndReason::kTrackStopped, CaptureEndReason::kViewClosed}) {
    terminals_.clear();
    StartAudio();
    ASSERT_TRUE(SendRing({2, 8}));
    const auto credit = ring_->Write(Pcm(0.1f, 10));
    ASSERT_TRUE(credit);
    std::string payload, receipt;
    ASSERT_TRUE(PackGuestMicrophoneCredit(*credit, &payload));
    ASSERT_TRUE(host_.AudioPacket(payload, &receipt));
    // Committed, never read: a packet and a gap with no packet after it.
    ASSERT_TRUE(ring_->Write(Pcm(0.2f, 20)));
    ring_->CommitGap({base::Milliseconds(5), 1});
    // Note 3: the record is taken as the stream retires; loss the app
    // commits afterwards doesn't count.
    host_.OnAudioStreamAccounting(kAudio.generation, reason, {3, false}, {});
    ASSERT_EQ(1u, terminals_.size());
    ring_->CommitGap({base::Milliseconds(5), 1});
    host_.OnStreamEnded(kAudio.generation, reason);
    ASSERT_EQ(1u, terminals_.size());
    const auto& record = terminals_[0];
    EXPECT_EQ(kAudio, record.owner);
    const bool clean = reason == CaptureEndReason::kTrackStopped;
    EXPECT_EQ(clean ? 2u : 1u, record.app_packets);
    EXPECT_EQ(clean ? 1u : 0u, record.app_gaps);
    EXPECT_EQ(3u, record.ingress_dropped_packets);
    EXPECT_FALSE(record.downstream_results_final);
    EXPECT_EQ(!clean, record.accounting_incomplete);
    EXPECT_FALSE(record.accounting_invalid);
    host_.OnStreamEnded(kAudio.generation, reason);
    EXPECT_EQ(1u, terminals_.size());
  }
  // Video streams have no record.
  StartStream();
  host_.OnStreamEnded(kOwner.generation, CaptureEndReason::kTrackStopped);
  EXPECT_EQ(1u, terminals_.size());
}

TEST_F(GuestDisplayHostTest, AnInvalidRingWatermarkIsAProtocolFault) {
  StartAudio();
  // A sealed ring of the right size whose watermark the test controls.
  ring_ = std::make_unique<GuestMicrophoneRing>(
      kAudio, guest::media::ClockSample{0, 0, 1});
  ASSERT_TRUE(ring_->Configure(2, 8));
  struct stat info;
  ASSERT_EQ(0, fstat(ring_->DuplicateRing().get(), &info));
  const base::ScopedFD fd(
      memfd_create("test-ring", MFD_CLOEXEC | MFD_ALLOW_SEALING));
  ASSERT_TRUE(fd.is_valid());
  ASSERT_EQ(0, ftruncate(fd.get(), info.st_size));
  void* map = mmap(nullptr, info.st_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                   fd.get(), 0);
  ASSERT_NE(MAP_FAILED, map);
  auto* header = new (map) std::atomic<uint64_t>{0};
  ASSERT_EQ(0, fcntl(fd.get(), F_ADD_SEALS,
                     F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE |
                         F_SEAL_SEAL));
  std::string payload, receipt;
  ASSERT_TRUE(PackDisplayAudioRing(kAudio, {2, 8}, &payload));
  ASSERT_TRUE(host_.AudioRing(payload, fd));
  ASSERT_TRUE(PackGuestMicrophoneCredit({kAudio, 1}, &payload));
  header->store(2, std::memory_order_release);
  EXPECT_FALSE(host_.AudioPacket(payload, &receipt));  // Observes 0 packets.
  EXPECT_TRUE(faults_.empty());
  header->store(1, std::memory_order_release);  // The gap count went back.
  EXPECT_FALSE(host_.AudioPacket(payload, &receipt));
  EXPECT_EQ(std::vector<uint64_t>{kAudio.generation}, faults_);
  EXPECT_TRUE(audio_.empty());
  EXPECT_EQ(0, munmap(map, info.st_size));
}

}  // namespace
}  // namespace alloy::capture
