// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/audio_output.h"
#include "brave/alloy/guest/media/pcm_ring.h"
#include "brave/alloy/guest/media/reference_commands.h"
#include "brave/alloy/guest/media/reference_audio_rate.h"
#include "brave/alloy/guest/media/reference_playback_queue.h"
#include "brave/alloy/guest/media/reference_picture_admission.h"
#include "brave/alloy/guest/media/reference_player_failure.h"
#include "brave/alloy/guest/media/reference_player_io.h"
#include "brave/alloy/guest/media/reference_pulse_wait.h"
#include "brave/alloy/guest/media/reference_acquire_fence.h"
#include "brave/alloy/guest/media/reference_readback_destination.h"
#include "brave/alloy/guest/media/reference_readback_order.h"
#include "brave/alloy/guest/media/reference_video_geometry.h"
#include "brave/alloy/guest/media/reference_time_bridge.h"
#include "brave/alloy/guest/media/session_clock.h"
#include "brave/alloy/guest/media/reference_timeline.h"
#include "brave/alloy/guest/media/reference_window_geometry.h"
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <future>
#include <sstream>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/functional/callback_helpers.h"
#include "base/test/task_environment.h"
#include "brave/alloy/guest/session/extensions.h"
#include "media/audio/audio_device_description.h"
#include "media/audio/audio_device_info_accessor_for_tests.h"
#include "media/audio/audio_manager.h"
#include "media/audio/test_audio_thread.h"
#include "media/base/audio_parameters.h"
#include "services/audio/loopback_capture_delay.h"
#include "testing/gtest/include/gtest/gtest.h"
namespace alloy::guest::media {
namespace {
TEST(LoopbackCaptureDelay, GuestStartsWithoutExtraDelay) {
  EXPECT_EQ(::audio::InitialLoopbackCaptureDelay(true), base::Milliseconds(0));
}

TEST(LoopbackCaptureDelay, RegularStartsWithHardwareMargin) {
  EXPECT_EQ(::audio::InitialLoopbackCaptureDelay(false), base::Milliseconds(20));
}

TEST(ReferenceWindowGeometry, RejectsOldScaleEvenWhenPixelExtentsCoincide) {
  alloy::reference::WindowGeometry window;
  window.SuggestSize(1280, 800);
  window.SuggestSize(0, 0);  // Compositor deferred to the application.
  EXPECT_EQ(window.width, 1280);
  EXPECT_EQ(window.height, 800);
  auto previous = window;
  window.SuggestSize(640, 400);
  window.scale = 2;
  EXPECT_FALSE(window.MatchesBuffer(previous, 1280, 800));
  EXPECT_FALSE(window.MatchesBuffer(std::nullopt, 1280, 800));
  EXPECT_FALSE(window.MatchesBuffer(window, 640, 400));
  EXPECT_TRUE(window.MatchesBuffer(window, 1280, 800));
}

TEST(ReferenceAudioRate, PreservesPhaseAcrossPacketsButNotAcrossSourceCuts) {
  alloy::reference::LiveAudioRate rate;
  const std::array<float, 4> before{0, 0, 1, 1}, original = before;
  const std::array<float, 2> after{0, 0};
  EXPECT_EQ(rate.Convert(before, .75).pcm, (std::vector<float>{0, 0, .75f, .75f}));
  EXPECT_EQ(rate.Convert(after, .75).pcm, (std::vector<float>{.5f, .5f}));
  EXPECT_EQ(before, original);
  rate.ResetSource();
  EXPECT_EQ(rate.Convert(after, 1).pcm, (std::vector<float>{0, 0}));
}

// Model only Pulse, not the controller: every arrived packet is accepted,
// and the device consumes converted PCM at its own independently set clock.
// Stereo carries a split source-frame number so the played sample itself
// identifies its source reference, independent of the matcher's mapping.
class BufferedLiveAudio {
 public:
  static constexpr double kFramesPerUs = .048;
  static constexpr uint64_t kOrigin = 1'000'000;
  static constexpr size_t kPacket = 480;

  double Match(uint64_t app_us, double playhead) {
    return rate_.MatchPlayout(playhead, app_us, kSessionOffset);
  }
  void SameRouteDiscontinuity() { rate_.ResetSource(); }
  std::optional<double> Setpoint() const { return rate_.setpoint_us(); }

  void Submit(uint64_t source_frame, double step, size_t frames = kPacket) {
    std::vector<float> pcm(frames * 2);
    for (size_t i = 0; i < frames; ++i) {
      pcm[2 * i] = (source_frame + i) % 4096;
      pcm[2 * i + 1] = (source_frame + i) / 4096;
    }
    auto converted = rate_.Convert(pcm, step);
    rate_.Submitted(written_, converted.pcm.size() / 2,
                    kOrigin + kSessionOffset + source_frame * 1'000'000 / 48'000,
                    converted.first_source_frame, converted.source_step);
    writes_.push_back({written_, std::move(converted.pcm)});
    written_ += writes_.back().pcm.size() / 2;
  }

  std::optional<double> PlayedSource(double playhead) {
    const auto frame = static_cast<size_t>(playhead);
    while (writes_.size() > 1 && frame >= writes_[1].start) writes_.pop_front();
    const auto& write = writes_.front();
    if (frame < write.start || frame >= written_) return std::nullopt;
    const auto i = 2 * (frame - write.start);
    return double(write.pcm[i]) + 4096. * write.pcm[i + 1] + playhead - frame;
  }

 private:
  static constexpr int64_t kSessionOffset = -500'000;
  struct Write { size_t start; std::vector<float> pcm; };
  alloy::reference::LiveAudioRate rate_;
  std::deque<Write> writes_;
  size_t written_ = 0;
};

TEST(ReferenceAudioRate, PulseSlackDoesNotWindUpAnEmptyAppQueue) {
  for (const double ppm : {0., -50., 50.}) {
    SCOPED_TRACE(ppm);
    BufferedLiveAudio audio;
    constexpr auto kPacket = BufferedLiveAudio::kPacket;
    constexpr double kFramesPerUs = BufferedLiveAudio::kFramesPerUs;
    constexpr uint64_t kInitialLatencyUs = 30'000;
    for (size_t frame = 0; frame < 3 * kPacket; frame += kPacket) audio.Submit(frame, 1);
    double max_error = 0, max_change = 0;
    for (int i = 0; i < 180'100; ++i) {
      const auto elapsed_us = i * uint64_t{10'000};
      const auto app_us = BufferedLiveAudio::kOrigin + kInitialLatencyUs + elapsed_us;
      const double playhead = elapsed_us * kFramesPerUs * (1 + ppm * 1e-6);
      const auto played = audio.PlayedSource(playhead);
      ASSERT_TRUE(played) << i;
      // The first-second median under nominal resampling differs from the
      // initial latency by half a second of device drift.
      const double setpoint = kInitialLatencyUs - .495 * ppm;
      if (i >= 100) {
        const double latency = kInitialLatencyUs + elapsed_us - *played / kFramesPerUs;
        max_error = std::max(max_error, std::abs(latency - setpoint));
      }
      const double step = audio.Match(app_us, playhead);
      max_change = std::max(max_change, std::abs(step - 1));
      audio.Submit((i + 3) * kPacket, step);
    }
    EXPECT_LE(max_error, 2000);
    EXPECT_LT(max_change, 1 - .9995);
  }
}

TEST(ReferenceAudioRate, SourceTimestampJumpKeepsOriginalSetpoint) {
  BufferedLiveAudio audio;
  constexpr auto kPacket = BufferedLiveAudio::kPacket;
  constexpr auto kOrigin = BufferedLiveAudio::kOrigin;
  constexpr uint64_t kTargetUs = 30'000;
  for (unsigned i = 0; i <= 100; ++i) {
    audio.Submit(i * kPacket, 1);
    EXPECT_DOUBLE_EQ(1, audio.Match(kOrigin + kTargetUs + i * 10'000, i * kPacket));
  }
  audio.SameRouteDiscontinuity();
  // New mapping is 10 ms ahead of the old source timeline, at the same
  // monotonically advancing device position. Correction must be immediate
  // once the new PCM plays, not delayed by another startup measurement.
  audio.Submit(102 * kPacket, 1);
  EXPECT_DOUBLE_EQ(.9995, audio.Match(kOrigin + kTargetUs + 1'010'000, 101 * kPacket));
}

TEST(ReferenceAudioRate, RelocksExactlyOncePerChangedRouteOrFormat) {
  using Rate = alloy::reference::LiveAudioRate;
  Rate rate;
  const Rate::Route initial{"sink-a", 48'000, 2, 1};
  const Rate::Route changed_sink{"sink-b", 48'000, 2, 1};
  const Rate::Route changed_format{"sink-b", 44'100, 2, 1};
  EXPECT_TRUE(rate.SetRoute(initial));
  size_t frame = 0;
  auto observe = [&](uint64_t delay) {
    const auto source = 1'000'000 + frame * 1'000'000 / 48'000;
    rate.Submitted(frame, 480, source, 0, 1);
    const auto step = rate.MatchPlayout(frame, source + delay, 0);
    frame += 480;
    return step;
  };
  auto lock = [&](uint64_t delay) {
    EXPECT_FALSE(rate.setpoint_us());
    for (int i = 0; i < 100; ++i) {
      EXPECT_DOUBLE_EQ(1, observe(delay));
      EXPECT_FALSE(rate.setpoint_us());
    }
    EXPECT_DOUBLE_EQ(1, observe(delay));
    EXPECT_EQ(rate.setpoint_us(), delay);
  };
  lock(30'000);

  rate.ResetSource();  // Shed: new PCM span, same device.
  EXPECT_DOUBLE_EQ(1.0004, observe(35'000));
  rate.ResetPlayhead();  // Underrun.
  EXPECT_DOUBLE_EQ(1.0004, observe(35'000));
  rate.ResetPlayhead();  // Restart on the same route.
  EXPECT_DOUBLE_EQ(1.0004, observe(35'000));
  rate.ResetSource();  // Source timestamp jump.
  EXPECT_DOUBLE_EQ(1.0004, observe(35'000));
  EXPECT_FALSE(rate.SetRoute(initial));
  EXPECT_EQ(rate.setpoint_us(), 30'000);

  EXPECT_TRUE(rate.SetRoute(changed_sink));
  lock(50'000);
  EXPECT_FALSE(rate.SetRoute(changed_sink));
  EXPECT_DOUBLE_EQ(1.0004, observe(55'000));
  EXPECT_EQ(rate.setpoint_us(), 50'000);

  EXPECT_TRUE(rate.SetRoute(changed_format));
  lock(70'000);
  EXPECT_FALSE(rate.SetRoute(changed_format));
  EXPECT_DOUBLE_EQ(1.0004, observe(75'000));
  EXPECT_EQ(rate.setpoint_us(), 70'000);
}

TEST(GuestReferenceCommands, NumericCommandsRequireEveryOperand) {
  unsigned delay = 0;
  int x = 0, y = 0, dx = 0, dy = 0;
  std::istringstream no_delay(""), no_height("640"), bad_click("10 x"),
      short_wheel("10 20 -2"), valid_wheel("10 20 -2 3 ");
  EXPECT_FALSE(reference::ReadNumericOperands(no_delay, delay));
  EXPECT_FALSE(reference::ReadNumericOperands(no_height, x, y));
  EXPECT_FALSE(reference::ReadNumericOperands(bad_click, x, y));
  EXPECT_FALSE(reference::ReadNumericOperands(short_wheel, x, y, dx, dy));
  EXPECT_TRUE(reference::ReadNumericOperands(valid_wheel, x, y, dx, dy));
  EXPECT_EQ(-2, dx);
  EXPECT_EQ(3, dy);
}

TEST(GuestReferenceCommands, FailedInteractiveStartDoesNotMuteSubsequentRecording) {
  std::atomic<bool> interactive{false};
  EXPECT_FALSE(reference::StartReportedPlayback(interactive, true, [] { return false; }));
  EXPECT_TRUE(reference::StartReportedPlayback(interactive, false, [&] {
    EXPECT_FALSE(interactive.load());
    return true;
  }));
  EXPECT_FALSE(interactive.load());
  EXPECT_TRUE(reference::StartReportedPlayback(interactive, true, [] { return true; }));
  EXPECT_TRUE(interactive.load());
}

TEST(GuestReferenceAudio, OutputLossReleasesPlaybackOnlyCredits) {
  auto recorder_packet = std::make_shared<int>(1);
  auto playback_only_packet = std::make_shared<int>(2);
  const std::weak_ptr<int> playback_credit = playback_only_packet;
  std::deque playback{recorder_packet, std::move(playback_only_packet)};
  std::deque<std::shared_ptr<int>> retired;
  std::atomic<bool> output_lost{false};
  EXPECT_TRUE(reference::AbandonPlayback(output_lost, playback, retired));
  EXPECT_TRUE(output_lost.load());
  EXPECT_TRUE(playback.empty());
  retired.clear();
  EXPECT_TRUE(playback_credit.expired());
  EXPECT_EQ(1L, recorder_packet.use_count());
  EXPECT_FALSE(reference::AbandonPlayback(output_lost, playback, retired));
}

TEST(GuestReferenceAudio, PlaybackDequeuesWhileDisplayHoldsPlayerState) {
  reference::PlayerQueueLocks locks;
  std::deque<int> playback{42};
  std::lock_guard display(locks.StateMutex());
  auto dequeued = std::async(std::launch::async, [&]() -> std::optional<int> {
    std::unique_lock lock(locks.PlaybackMutex(), std::try_to_lock);
    if (!lock) return {};
    const int packet = playback.front();
    playback.pop_front();
    return packet;
  });
  EXPECT_EQ(dequeued.get(), 42);
  EXPECT_TRUE(playback.empty());
}

TEST(GuestReferenceAudio, TriggersOncePerRecoveryEvenWhenTimingStaysStopped) {
  reference::LiveAudioRecovery recovery;
  EXPECT_FALSE(recovery.ShouldTrigger(false, 7680, 7680, {}));
  EXPECT_TRUE(recovery.ShouldTrigger(false, 7680, 11520, {}));
  EXPECT_FALSE(recovery.ShouldTrigger(false, 7680, 15360, 7680));  // Delayed callback for this stop.
  EXPECT_FALSE(recovery.ShouldTrigger(false, 7680, 19200, 15360));  // Still a cached timing sample.
  EXPECT_TRUE(recovery.ShouldTrigger(false, 15360, 19200, 15360));  // A distinct stop.
  EXPECT_FALSE(recovery.ShouldTrigger(false, 15360, 23040, 15360));
  EXPECT_FALSE(recovery.ShouldTrigger(true, 19200, 23040, 15360));
  EXPECT_TRUE(recovery.ShouldTrigger(false, 23040, 26880, 15360));  // Timing also detects a later stop.
}

TEST(GuestReferencePicture, RecorderOverflowStillAdmitsNativeIdentityReadback) {
  reference::PictureAdmission admission;
  for (size_t i = 0; i < admission.kRecorderCapacity; ++i)
    ASSERT_TRUE(admission.AdmitPicture(false).record);
  const auto overflow = admission.AdmitPicture(true);
  EXPECT_TRUE(overflow.display);
  EXPECT_TRUE(overflow.readback);
  EXPECT_FALSE(overflow.record);
}

TEST(GuestReferencePicture, PostStallBurstDrainsInIngressOrderWithoutLosingIdentityOrPts) {
  reference::PictureAdmission admission;
  struct Picture {
    uint64_t sequence;
    uint64_t ready_app_us;
  };
  constexpr size_t kBurst = 16;
  constexpr uint64_t kFirstAdmissionUs = 1'000'000;
  constexpr uint64_t kArrivalIntervalUs = 20;
  reference::RecorderPictureQueue<Picture> queue;
  std::array<reference::RecorderPictureQueue<Picture>::Slot, kBurst> slots;
  for (size_t i = 0; i < kBurst; ++i) {
    const auto decision = admission.AdmitPicture(true);
    ASSERT_TRUE(decision.display) << i;
    ASSERT_TRUE(decision.readback) << i;
    ASSERT_TRUE(decision.record) << i;
    slots[i] = queue.Reserve();
  }
  // One extra outstanding picture is sustained pressure at the app bound.
  const auto overflow = admission.AdmitPicture(true);
  EXPECT_TRUE(overflow.display);
  EXPECT_FALSE(overflow.readback);
  EXPECT_FALSE(overflow.record);
  for (size_t remaining = kBurst; remaining; --remaining) {
    const size_t i = remaining - 1;
    queue.Complete(slots[i], std::make_shared<const Picture>(
        Picture{100 + i, kFirstAdmissionUs + kArrivalIntervalUs * i}));
    admission.ReadbackFinished();
    EXPECT_EQ(i == 0, queue.HasReadyPicture());
  }
  reference::PictureAdmissionTimeline timeline;
  for (size_t i = 0; i < kBurst; ++i) {
    ASSERT_TRUE(queue.HasReadyPicture());
    const auto picture = queue.TakeReadyPicture();
    EXPECT_EQ(100 + i, picture->sequence);
    uint64_t pts = 0;
    ASSERT_TRUE(timeline.Accept(*picture, &pts));
    EXPECT_EQ(kArrivalIntervalUs * i, pts);
    admission.RecorderDequeued();
  }
  EXPECT_FALSE(queue.HasReadyPicture());
  const auto recovered = admission.AdmitPicture(true);
  EXPECT_TRUE(recovered.readback);
  EXPECT_TRUE(recovered.record);
}

TEST(GuestReferencePicture, ReadyCpuPictureWaitsForEarlierGpuReadback) {
  reference::RecorderPictureQueue<uint64_t> queue;
  auto gpu = queue.Reserve();
  auto cpu = queue.Reserve();
  queue.Complete(cpu, std::make_shared<const uint64_t>(20));
  EXPECT_FALSE(queue.HasReadyPicture());
  queue.Complete(gpu, std::make_shared<const uint64_t>(10));
  ASSERT_TRUE(queue.HasReadyPicture());
  EXPECT_EQ(10u, *queue.TakeReadyPicture());
  ASSERT_TRUE(queue.HasReadyPicture());
  EXPECT_EQ(20u, *queue.TakeReadyPicture());
  EXPECT_FALSE(queue.HasReadyPicture());
}

TEST(GuestReferencePicture, NativeReadbackLeaseBoundIncludesWorkInFlight) {
  reference::PictureAdmission admission;
  for (size_t i = 0; i < admission.kRecorderCapacity; ++i)
    ASSERT_TRUE(admission.AdmitPicture(false).record);
  for (size_t i = 0; i < admission.kReadbackCapacity; ++i) {
    const auto queued = admission.AdmitPicture(true);
    ASSERT_TRUE(queued.readback);
    ASSERT_FALSE(queued.record);
  }
  // A free encoder slot does not make room for a native lease.
  admission.RecorderDequeued();
  const auto full = admission.AdmitPicture(true);
  EXPECT_TRUE(full.display);
  EXPECT_FALSE(full.readback);
  EXPECT_FALSE(full.record);
  admission.ReadbackFinished();
  const auto recovered = admission.AdmitPicture(true);
  EXPECT_TRUE(recovered.display);
  EXPECT_TRUE(recovered.readback);
  EXPECT_TRUE(recovered.record);
}

enum class ReadbackStep { kAcquire, kBlit, kRegister, kQuarantine, kWait, kBegin, kCopy, kEnd };
struct TestReadback {
  using Step = ReadbackStep;
  std::vector<Step> calls;
  std::optional<Step> fail;
  bool Call(Step step) { calls.push_back(step); return step != fail; }
  bool WaitAcquire() { return Call(Step::kAcquire); }
  bool Blit() { return Call(Step::kBlit); }
  bool ExportAndRegisterFence() { return Call(Step::kRegister); }
  void QuarantineSource() { Call(Step::kQuarantine); }
  bool WaitRelease() { return Call(Step::kWait); }
  bool BeginCpuRead() { return Call(Step::kBegin); }
  bool CopyRows() { return Call(Step::kCopy); }
  bool EndCpuRead() { return Call(Step::kEnd); }
};

TEST(GuestReferencePicture, ReadbackOrdersGpuAndCpuOwnership) {
  using S = ReadbackStep;
  const std::vector<S> success{S::kAcquire, S::kBlit, S::kRegister, S::kWait, S::kBegin, S::kCopy, S::kEnd};
  TestReadback readback;
  const auto submitted = reference::SubmitReadbackInOrder(readback);
  EXPECT_EQ(readback.calls, (std::vector<S>{S::kAcquire, S::kBlit, S::kRegister}));
  TestReadback next;
  const auto second = reference::SubmitReadbackInOrder(next);
  EXPECT_EQ(next.calls, readback.calls);
  EXPECT_TRUE(reference::CompleteReadbackInOrder(readback, submitted));
  EXPECT_TRUE(reference::CompleteReadbackInOrder(next, second));
  EXPECT_EQ(readback.calls, success);
  auto check = [](S fail, std::vector<S> expected) {
    TestReadback readback;
    readback.fail = fail;
    const auto submitted = reference::SubmitReadbackInOrder(readback);
    EXPECT_FALSE(reference::CompleteReadbackInOrder(readback, submitted));
    EXPECT_EQ(readback.calls, expected);
  };
  check(S::kAcquire, {S::kAcquire});
  check(S::kBlit, {S::kAcquire, S::kBlit, S::kRegister, S::kWait});
  check(S::kRegister, {S::kAcquire, S::kBlit, S::kRegister, S::kQuarantine});
  check(S::kWait, {S::kAcquire, S::kBlit, S::kRegister, S::kWait});
  check(S::kBegin, {S::kAcquire, S::kBlit, S::kRegister, S::kWait, S::kBegin});
  check(S::kCopy, success);
  check(S::kEnd, success);
}

TEST(GuestReferencePicture, DestinationSlotWaitsForLastImmutableOwner) {
  using Pool = reference::ReadbackDestinations<1>;
  Pool pool;
  ASSERT_TRUE(pool.SetGeometry(1, 2));
  auto producer = std::make_shared<Pool::Lease>(pool.Take());
  ASSERT_TRUE(*producer);
  const uint8_t first[]{1, 2, 3, 4, 222, 5, 6, 7, 8, 222};
  producer->CopyRows(first, 5);
  auto encoder = std::shared_ptr<const reference::PixelStorage>(producer, &producer->pixels());
  auto snapshot = encoder;
  producer.reset();
  encoder.reset();
  EXPECT_FALSE(pool.Take());
  EXPECT_EQ((std::vector<uint8_t>{1, 2, 3, 4, 5, 6, 7, 8}),
            std::vector<uint8_t>(snapshot->data(), snapshot->data() + snapshot->size()));
  const auto* address = snapshot->data();
  snapshot.reset();
  auto next = pool.Take();
  ASSERT_TRUE(next);
  EXPECT_EQ(address, next.pixels().data());
}

TEST(GuestReferencePicture, DestinationResizeDoesNotChangeLeasedPixels) {
  using Pool = reference::ReadbackDestinations<2>;
  auto pool = std::make_unique<Pool>();
  ASSERT_TRUE(pool->SetGeometry(1, 1));
  auto previous = pool->Take();
  ASSERT_TRUE(previous);
  const uint8_t first[]{1, 2, 3, 4};
  previous.CopyRows(first, 4);
  ASSERT_TRUE(pool->SetGeometry(3, 1));
  auto resized = pool->Take();
  ASSERT_TRUE(resized);
  const uint8_t second[]{11, 12, 13, 14, 21, 22, 23, 24, 31, 32, 33, 34};
  resized.CopyRows(second, 12);
  auto another = pool->Take();
  ASSERT_TRUE(another);
  EXPECT_EQ(12u, another.pixels().size());
  pool.reset();
  EXPECT_EQ(std::vector<uint8_t>(std::begin(first), std::end(first)),
            std::vector<uint8_t>(previous.pixels().data(), previous.pixels().data() + previous.pixels().size()));
  EXPECT_EQ(std::vector<uint8_t>(std::begin(second), std::end(second)),
            std::vector<uint8_t>(resized.pixels().data(), resized.pixels().data() + resized.pixels().size()));
}

struct CountingPixelStorage : reference::PixelStorage {
  explicit CountingPixelStorage(size_t size) : PixelStorage(size) { ++allocations; }
  inline static size_t allocations = 0;
};

TEST(GuestReferencePicture, DestinationCheckoutDoesNotAllocateAtStableGeometry) {
  reference::ReadbackDestinations<3, CountingPixelStorage> pool;
  CountingPixelStorage::allocations = 0;
  EXPECT_FALSE(pool.Take());
  ASSERT_TRUE(pool.SetGeometry(3, 2));
  EXPECT_EQ(3u, CountingPixelStorage::allocations);
  EXPECT_FALSE(pool.SetGeometry(3, 2));
  auto first = pool.Take();
  auto second = pool.Take();
  auto third = pool.Take();
  ASSERT_TRUE(first && second && third);
  EXPECT_FALSE(pool.Take());
  const auto* address = second.pixels().data();
  second = {};
  auto reused = pool.Take();
  ASSERT_TRUE(reused);
  EXPECT_EQ(address, reused.pixels().data());
  EXPECT_EQ(3u, CountingPixelStorage::allocations);
}

TEST(GuestReferencePicture, VirtualDisplayReusesTwoDestinationsUntilByteSizeChanges) {
  reference::ReadbackDestinations<2, CountingPixelStorage> pool;
  CountingPixelStorage::allocations = 0;
  auto snapshot = [&](size_t bytes, int value) {
    return pool.CopyBytes(bytes, [value](void* out, size_t size) {
      std::memset(out, value, size);
      return size;
    });
  };

  auto first = snapshot(8, 1);
  auto second = snapshot(8, 2);
  ASSERT_TRUE(first && second);
  EXPECT_NE(first->data(), second->data());
  EXPECT_EQ(1, first->data()[0]);
  EXPECT_EQ(2u, CountingPixelStorage::allocations);
  const auto* first_address = first->data();
  first.reset();
  auto third = snapshot(8, 3);
  ASSERT_TRUE(third);
  EXPECT_EQ(first_address, third->data());
  EXPECT_EQ(3, third->data()[7]);
  EXPECT_EQ(2, second->data()[7]);
  EXPECT_EQ(2u, CountingPixelStorage::allocations);

  auto resized = snapshot(12, 4);
  ASSERT_TRUE(resized);
  EXPECT_EQ(12u, resized->size());
  EXPECT_EQ(4, resized->data()[11]);
  EXPECT_EQ(3, third->data()[7]);
  EXPECT_EQ(2, second->data()[7]);
  EXPECT_EQ(4u, CountingPixelStorage::allocations);

  EXPECT_FALSE(pool.CopyBytes(12, [](void*, size_t size) { return size - 1; }));
  ASSERT_TRUE(snapshot(12, 5));
  EXPECT_EQ(4u, CountingPixelStorage::allocations);
}

TEST(GuestReferencePicture, CachedReadbackLayoutAlignsOddRowsAndAllocation) {
  const auto odd = reference::CachedReadbackLayout(1689, 1387, 65536);
  const auto even = reference::CachedReadbackLayout(1920, 1080, 4096);
  ASSERT_TRUE(odd && even);
  EXPECT_EQ(6784u, odd->pitch);
  EXPECT_EQ(144u * 65536u, odd->extent);
  EXPECT_EQ(7680u, even->pitch);
  EXPECT_EQ(2025u * 4096u, even->extent);
  EXPECT_FALSE(reference::CachedReadbackLayout(0, 1080, 4096));
  EXPECT_FALSE(reference::CachedReadbackLayout(1920, 1080, 0));
  EXPECT_FALSE(reference::CachedReadbackLayout(1920, 1080, 3));
  EXPECT_FALSE(reference::CachedReadbackLayout(INT32_MAX, 1080, 4096));
}

TEST(GuestReferencePicture, RecordingSelectsNativeGeometryAndPreservesSegmentTick) {
  const auto odd = reference::NativeRecordingSize(1689, 1387, 6784);
  const auto resized = reference::NativeRecordingSize(1920, 1080, 7680);
  ASSERT_TRUE(odd && resized);
  EXPECT_EQ(odd->RowBytes(), 6756u);
  EXPECT_EQ(odd->Bytes(), 1689u * 1387u * 4u);
  EXPECT_FALSE(reference::NativeRecordingSize(1689, 1387, 6755));
  EXPECT_FALSE(reference::NativeRecordingSize(0, 1387, 6756));
  EXPECT_FALSE(reference::NativeRecordingSize(32768, 32768, 32768 * 4));
  reference::RecordingGeometry geometry;
  EXPECT_TRUE(geometry.NeedsSegment(*odd));
  geometry.BeginSegment(*odd, 0);
  EXPECT_FALSE(geometry.NeedsSegment(*odd));
  EXPECT_TRUE(geometry.NeedsSegment(*resized));
  geometry.BeginSegment(*resized, 166799);
  EXPECT_EQ(geometry.base_us(), 166000u);
  EXPECT_EQ(geometry.SegmentPts(166799), 799u);
  EXPECT_EQ(geometry.SegmentPts(183567), 17567u);
  EXPECT_TRUE(geometry.NeedsSegment(*odd));
}

TEST(GuestReferencePicture, RecordingFileTimeIsTheNearestMillisecondAndAdvances) {
  const auto times = [](std::vector<uint64_t> arrivals) {
    std::vector<uint64_t> result;
    std::optional<uint64_t> previous;
    for (const auto pts : arrivals)
      result.push_back(*(previous = reference::RecordingFileTime(pts, previous)));
    return result;
  };
  using Times = std::vector<uint64_t>;
  EXPECT_EQ(times({0, 16499, 33500, 50001}), (Times{0, 16000, 34000, 50000}));
  // Two pictures of one recording that both got 70 ms.
  EXPECT_EQ(times({69786, 70445, 87575}), (Times{70000, 71000, 88000}));
  // A burst is spread out, and later pictures have their own time again.
  EXPECT_EQ(times({100, 120, 140, 160, 3400, 16700}), (Times{0, 1000, 2000, 3000, 4000, 17000}));
}

TEST(GuestReferencePicture, RecordingFileTimeAdvancesAcrossSegments) {
  reference::RecordingGeometry geometry;
  geometry.BeginSegment({640, 480}, 0);
  const auto last = reference::RecordingFileTime(166600, 150000);
  const auto next = reference::RecordingFileTime(167100, last);
  EXPECT_EQ(geometry.SegmentPts(last), 167000u);
  geometry.BeginSegment({800, 600}, next);
  EXPECT_EQ(geometry.base_us(), 168000u);
  EXPECT_EQ(geometry.SegmentPts(next), 0u);
}

TEST(GuestReferencePulse, ShutdownWakesBlockedWriteWait) {
  reference::PulseWait<> wait;
  std::promise<void> waiting, returned;
  auto done = returned.get_future();
  std::thread writer([&] {
    wait.WaitForPulseProgress(std::chrono::steady_clock::now(),
                             [&] { waiting.set_value(); }, [] {});
    returned.set_value();
  });
  waiting.get_future().wait();
  wait.BeginShutdown();
  const auto state = done.wait_for(std::chrono::seconds(2));
  // Rescue the waiter if shutdown missed it; a failed test must still join.
  wait.Signal();
  writer.join();
  EXPECT_EQ(std::future_status::ready, state);
}

struct PulseTestClock : std::chrono::steady_clock {
  static time_point now() { return time; }
  static inline time_point time{};
};

TEST(GuestReferencePulse, ShutdownOnlyEndsAStalledDrainWait) {
  using Wait = reference::PulseWait<PulseTestClock>;
  PulseTestClock::time = {};
  Wait wait;
  Wait::Progress drain;
  wait.BeginShutdown();
  drain.ObserveReadIndex(0);
  // PCM consumption spans several idle intervals after shutdown. Make the
  // fake clock reach each deadline as the condition wait releases the loop.
  for (int64_t read = 8; read <= 24; read += 8) {
    PulseTestClock::time += Wait::kShutdownIdleLimit / 2;
    drain.ObserveReadIndex(read);
    EXPECT_TRUE(wait.WaitForPulseProgress(drain.time(),
        [] { PulseTestClock::time += Wait::kShutdownIdleLimit; }, [] {}));
  }
  drain.ObserveReadIndex(24);  // A timing callback without PCM progress.
  EXPECT_FALSE(wait.WaitForPulseProgress(drain.time(),
      [] { ADD_FAILURE() << "A stalled drain must not wait again"; }, [] {}));
}

TEST(GuestReferencePlayer, InvalidOutputDirectoryReturnsStartupFailure) {
  base::ScopedTempDir root;
  ASSERT_TRUE(root.CreateUniqueTempDir());
  const auto file = root.GetPath().AppendASCII("file").value();
  ASSERT_TRUE(std::ofstream(file).good());
  EXPECT_FALSE(reference::OutputDirectory().Make(file + "/output"));
  EXPECT_FALSE(reference::OutputDirectory().Make(""));
  EXPECT_TRUE(reference::OutputDirectory().Make(root.GetPath().AppendASCII("fresh").value()));
  EXPECT_FALSE(reference::OutputDirectory().Make(root.GetPath().AppendASCII("fresh").value()));
  EXPECT_TRUE(reference::OutputDirectory().Make(root.GetPath().AppendASCII("a/b/c/").value()));
  EXPECT_TRUE(base::DirectoryExists(root.GetPath().AppendASCII("a/b/c")));
}

TEST(GuestReferencePlayer, AnExchangedRecordingDirectoryGetsNoFile) {
  base::ScopedTempDir root;
  ASSERT_TRUE(root.CreateUniqueTempDir());
  const auto path = root.GetPath().AppendASCII("recording"), moved = root.GetPath().AppendASCII("moved");
  reference::OutputDirectory output;
  ASSERT_TRUE(output.Make(path.value()));
  ASSERT_TRUE(base::Move(path, moved));
  ASSERT_TRUE(base::CreateDirectoryAndGetError(path, nullptr));
  std::ofstream stream;
  ASSERT_TRUE(output.Open(stream, "presented.jsonl"));
  stream << "{}\n";
  stream.close();
  EXPECT_TRUE(output.Write("result.json", "{}\n"));
  EXPECT_TRUE(output.Write("part", "0"));
  EXPECT_TRUE(output.Rename("part", "video.mkv"));
  const std::string in_child = reference::OutputDirectory::kInChild;
  EXPECT_TRUE(reference::Wait(output.Spawn(
      {"sh", "-c", "cat \"$0/video.mkv\" > \"$0/recording.mkv\"; echo done", in_child}, -1, "muxer.log")));
  EXPECT_TRUE(base::IsDirectoryEmpty(path));
  std::string text;
  EXPECT_TRUE(base::ReadFileToString(moved.AppendASCII("presented.jsonl"), &text)); EXPECT_EQ("{}\n", text);
  EXPECT_TRUE(base::ReadFileToString(moved.AppendASCII("result.json"), &text)); EXPECT_EQ("{}\n", text);
  EXPECT_TRUE(base::ReadFileToString(moved.AppendASCII("recording.mkv"), &text)); EXPECT_EQ("0", text);
  EXPECT_TRUE(base::ReadFileToString(moved.AppendASCII("muxer.log"), &text)); EXPECT_EQ("done\n", text);
  EXPECT_FALSE(base::PathExists(moved.AppendASCII("part")));
  EXPECT_TRUE(output.Remove("video.mkv"));
  EXPECT_FALSE(base::PathExists(moved.AppendASCII("video.mkv")));
}

TEST(GuestReferencePlayer, ARecordingTakesNoFileOverAndFollowsNoLink) {
  base::ScopedTempDir root;
  ASSERT_TRUE(root.CreateUniqueTempDir());
  const auto path = root.GetPath().AppendASCII("recording"), outside = root.GetPath().AppendASCII("outside");
  reference::OutputDirectory output;
  ASSERT_TRUE(output.Make(path.value()));
  ASSERT_TRUE(base::CreateSymbolicLink(outside, path.AppendASCII("result.json")));
  ASSERT_TRUE(base::WriteFile(path.AppendASCII("playback.jsonl"), "mine"));
  EXPECT_FALSE(output.Write("result.json", "{}"));
  std::ofstream stream;
  EXPECT_FALSE(output.Open(stream, "playback.jsonl"));
  EXPECT_FALSE(stream.good());
  EXPECT_EQ(-1, output.Spawn({"true"}, -1, "playback.jsonl"));
  EXPECT_FALSE(output.Rename("playback.jsonl", "result.json"));
  EXPECT_FALSE(base::PathExists(outside));
  std::string text;
  EXPECT_TRUE(base::ReadFileToString(path.AppendASCII("playback.jsonl"), &text));
  EXPECT_EQ("mine", text);
}

TEST(GuestReferencePlayer, PlaybackEvidenceReportsBufferedCloseFailure) {
  std::ofstream evidence("/dev/full");
  ASSERT_TRUE(evidence.good());
  evidence << "playback observation\n";
  ASSERT_TRUE(evidence.good());  // Buffered; the error is only visible on close.
  EXPECT_FALSE(reference::ClosePlaybackEvidence(evidence));
  EXPECT_FALSE(evidence.is_open());
}

TEST(GuestReferencePicture, FenceDuplicationFailureDoesNotPoll) {
  const auto wait = +[](pollfd* descriptors, nfds_t, int) {
    EXPECT_GE(descriptors[0].fd, 0);
    descriptors[0].revents = POLLIN;
    return 1;
  };
  EXPECT_FALSE(reference::WaitForReadbackAcquireFence(-1, wait));
  EXPECT_TRUE(reference::WaitForReadbackAcquireFence(7, wait));
}

const Owner kOwner{1, 2, 3, 4};
constexpr std::array<float, 4> kLeft{0.25f, -0.25f, 0.5f, -0.5f};
constexpr std::array<float, 4> kRight{-0.75f, 0.75f, -1.0f, 1.0f};
const float* kPcm[] = {kLeft.data(), kRight.data()};
TEST(GuestReferencePlayer, FailurePublicationSharesTheStartupWaitLock) {
  std::atomic<bool> failed = false;
  std::condition_variable cv;
  // Observe the predicate on both sides of the notifier's critical section,
  // without trying to win the scheduler-dependent wait/notify race.
  struct StartupWaitLock {
    std::atomic<bool>& failed;
    bool acquired = false, published_under_lock = false;
    void lock() { acquired = !failed; }
    void unlock() { published_under_lock = acquired && failed; }
  } lock{failed};
  EXPECT_TRUE(alloy::reference::PublishPlayerFailure(lock, cv, failed));
  EXPECT_TRUE(lock.published_under_lock);
  EXPECT_FALSE(alloy::reference::PublishPlayerFailure(lock, cv, failed));
}
TEST(GuestReferencePlayer, WindowSelectionAndEvidenceUseOneClockSample) {
  using alloy::reference::WindowClockSample;
  struct Frame {
    uint64_t reference;
    uint64_t GetReferenceTimeUs() const { return reference; }
  } ready{1080}, future{1100};
  std::mutex mutex;
  std::deque<Frame*> queue{&ready, &future};
  Frame* front = nullptr;
  int samples = 0;
  const auto selection = alloy::reference::SelectWindowFrame(mutex, queue, front, 1000, [&] {
    // If the mapper samples after selection, it sees a new epoch and would
    // claim that the already-eligible frame cannot be presented at 1000 us.
    return ++samples == 1 ? WindowClockSample{100, 10, 1} : WindowClockSample{-100, 20, 2};
  }, [] { return 990; });
  ASSERT_TRUE(selection);
  EXPECT_EQ(&ready, front);
  EXPECT_EQ(&future, queue.front());
  EXPECT_EQ(1, samples);
  EXPECT_EQ(1090u, selection->target_reference);
  EXPECT_EQ(1000u, selection->next_due_app);
  EXPECT_EQ(990u, selection->reference_app);
  EXPECT_EQ(1u, selection->clock_generation);
}
bool Configure(PcmRing& ring, uint32_t slots = 2) {
  return ring.Configure(slots, slots * 32, 48000, ::media::CHANNEL_LAYOUT_STEREO, 2, 4);
}
TEST(GuestPcm, CopiesPlanesBeforeCallbackReturns) {
  PcmRing ring;
  ASSERT_TRUE(Configure(ring));
  std::array<float, 4> left = kLeft;
  const float* data[] = {left.data(), kRight.data()};
  ASSERT_TRUE(ring.Capture(kOwner, data, 4, 123, 1234567, 0));
  left.fill(0);
  auto packet = ring.Take(); ASSERT_TRUE(packet);
  std::array<float, 8> actual;
  ASSERT_EQ(32, pread(ring.Handle(packet->token), actual.data(), 32, 0));
  for (int i = 0; i < 4; ++i) { EXPECT_EQ(kLeft[i], actual[i]); EXPECT_EQ(kRight[i], actual[i + 4]); }
  EXPECT_EQ(123u, packet->time_us);
  EXPECT_EQ(1234567, packet->source_us);
}
TEST(GuestPcm, FullPoolDropsWithoutOverwritingAndReportsSampleGap) {
  PcmRing ring; ASSERT_TRUE(Configure(ring, 1));
  ASSERT_TRUE(ring.Capture(kOwner, kPcm, 4, 1, 1001, 0));
  auto held = ring.Take(); ASSERT_TRUE(held);
  EXPECT_FALSE(ring.Capture(kOwner, kPcm, 4, 2, 1002, 0));
  EXPECT_EQ(4u, ring.dropped_frames());
  std::array<float, 8> actual;
  ASSERT_EQ(32, pread(ring.Handle(held->token), actual.data(), 32, 0));
  EXPECT_EQ(kLeft[0], actual[0]);
  EXPECT_TRUE(ring.Release(kOwner, held->token));
  ASSERT_TRUE(ring.Capture(kOwner, kPcm, 4, 3, 1003, 0));
  auto next = ring.Take(); ASSERT_TRUE(next);
  EXPECT_EQ(8u, next->first_sample); EXPECT_EQ(3u, next->sequence);
  EXPECT_EQ(4u, next->dropped_frames);
}
TEST(GuestPcm, OriginalOwnerAndTokenAreTheOnlyReleaseAuthority) {
  PcmRing ring; ASSERT_TRUE(Configure(ring, 1));
  ASSERT_TRUE(ring.Capture(kOwner, kPcm, 4, 1, 1, 0));
  auto packet = ring.Take(); ASSERT_TRUE(packet);
  auto wrong = kOwner; ++wrong.document;
  EXPECT_FALSE(ring.Release(wrong, packet->token));
  EXPECT_FALSE(ring.Release(kOwner, packet->token + 1));
  EXPECT_TRUE(ring.Release(kOwner, packet->token));
  EXPECT_FALSE(ring.Release(kOwner, packet->token));
}
TEST(GuestPcm, PublicationDuringTakePreservesTokenOrderAndReclaimsSlots) {
  PcmRing ring;
  ASSERT_TRUE(Configure(ring, 2));
  auto first = ring.TakeForTest([&] {
    // The old UI scan just passed free slot A. Complete both captures
    // before it inspects B; no scheduler timing is involved.
    EXPECT_TRUE(ring.Capture(kOwner, kPcm, 4, 1, 1, 0));
    EXPECT_TRUE(ring.Capture(kOwner, kPcm, 4, 2, 2, 0));
  });
  if (!first) first = ring.Take();
  auto second = ring.Take();
  ASSERT_TRUE(first);
  ASSERT_TRUE(second);
  EXPECT_EQ(1u, first->token);
  EXPECT_EQ(2u, second->token);
  EXPECT_TRUE(ring.Release(first->owner, first->token));
  EXPECT_TRUE(ring.Release(second->owner, second->token));
  EXPECT_FALSE(ring.Ready());
  EXPECT_TRUE(ring.Capture(kOwner, kPcm, 4, 3, 3, 0));
  EXPECT_TRUE(ring.Capture(kOwner, kPcm, 4, 4, 4, 0));
}
TEST(GuestPcm, NavigationAndRestartRetireSourceEpochWithoutMutatingOldLease) {
  PcmRing ring; ASSERT_TRUE(Configure(ring));
  ASSERT_TRUE(ring.Capture(kOwner, kPcm, 4, 1, 1, 0));
  auto first = ring.Take(); ASSERT_TRUE(first);
  auto next_owner = kOwner; ++next_owner.document;
  ASSERT_TRUE(ring.Capture(next_owner, kPcm, 4, 2, 2, 0));
  auto next = ring.Take(); ASSERT_TRUE(next);
  EXPECT_GT(next->generation, first->generation); EXPECT_EQ(0u, next->first_sample);
  EXPECT_TRUE(ring.Release(kOwner, first->token));
  ASSERT_TRUE(ring.Capture(next_owner, kPcm, 4, 3, 3, 0, true));
  auto restarted = ring.Take(); ASSERT_TRUE(restarted);
  EXPECT_GT(restarted->generation, next->generation); EXPECT_EQ(0u, restarted->first_sample);
}
TEST(GuestPcm, NativeGlitchHasDurationAndMissingSamplePositions) {
  PcmRing ring; ASSERT_TRUE(Configure(ring));
  ASSERT_TRUE(ring.Capture(kOwner, kPcm, 4, 1, 1, 1000));
  auto packet = ring.Take(); ASSERT_TRUE(packet);
  EXPECT_EQ(48u, packet->first_sample); EXPECT_EQ(48u, packet->dropped_frames);
  EXPECT_EQ(1000u, packet->gap_us);
}
TEST(GuestPcm, ShortPacketIsTightlyPackedAndBoundsAreExact) {
  PcmRing ring; ASSERT_TRUE(Configure(ring));
  ASSERT_TRUE(ring.Capture(kOwner, kPcm, 2, 1, 1, 0));
  auto packet = ring.Take(); ASSERT_TRUE(packet); EXPECT_EQ(16u, packet->bytes);
  std::array<float, 4> actual;
  ASSERT_EQ(16, pread(ring.Handle(packet->token), actual.data(), 16, 0));
  EXPECT_EQ(kLeft[0], actual[0]); EXPECT_EQ(kLeft[1], actual[1]);
  EXPECT_EQ(kRight[0], actual[2]); EXPECT_EQ(kRight[1], actual[3]);
}
TEST(GuestPcm, SealsRefuseWritesAndResizeAndMappingSurvivesProducer) {
  void* mapping = MAP_FAILED;
  {
    PcmRing ring; ASSERT_TRUE(Configure(ring));
    ASSERT_TRUE(ring.Capture(kOwner, kPcm, 4, 1, 1, 0));
    auto packet = ring.Take(); ASSERT_TRUE(packet);
    const int fd = ring.Handle(packet->token);
    EXPECT_LT(pwrite(fd, kLeft.data(), 4, 0), 0);
    EXPECT_LT(ftruncate(fd, 0), 0);
    EXPECT_EQ(MAP_FAILED, mmap(nullptr, 32, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    mapping = mmap(nullptr, 32, PROT_READ, MAP_SHARED, fd, 0);
    ASSERT_NE(MAP_FAILED, mapping);
    ring.Retire(); EXPECT_FALSE(ring.Capture(kOwner, kPcm, 4, 2, 2, 0));
  }
  EXPECT_EQ(kLeft[0], static_cast<const float*>(mapping)[0]);
  EXPECT_EQ(0, munmap(mapping, 32));
}
TEST(GuestPcm, InvalidConfigurationAndPacketsCannotCrossCapacity) {
  PcmRing ring;
  EXPECT_FALSE(ring.Configure(0, 32, 48000, 3, 2, 4));
  EXPECT_FALSE(ring.Configure(2, 63, 48000, 3, 2, 4));
  EXPECT_FALSE(ring.Configure(1, 32, 0, 3, 2, 4));
  ASSERT_TRUE(Configure(ring, 1));
  EXPECT_FALSE(Configure(ring));
  EXPECT_FALSE(ring.Capture(kOwner, nullptr, 4, 1, 1, 0));
  EXPECT_FALSE(ring.Capture(kOwner, kPcm, 5, 1, 1, 0));
  EXPECT_FALSE(ring.Ready()); EXPECT_EQ(9u, ring.dropped_frames());
}
TEST(GuestPcm, MetadataCarriesMicrosecondsAndRejectsMalformedExtents) {
  PcmRing ring; ASSERT_TRUE(Configure(ring));
  ASSERT_TRUE(ring.Capture(kOwner, kPcm, 4, 1234567, 2345678, 0));
  auto packet = ring.Take(); ASSERT_TRUE(packet);
  std::string text; ASSERT_TRUE(PackPcm(*packet, &text));
  PcmInfo copy; ASSERT_TRUE(UnpackPcm(kOwner, text, &copy));
  EXPECT_EQ(1234567u, copy.time_us); EXPECT_EQ(2345678, copy.source_us);
  std::vector<std::string> fields; ASSERT_TRUE(UnpackFields(text, 14, &fields));
  fields[12] = "31"; ASSERT_TRUE(PackFields(fields, &text)); EXPECT_FALSE(UnpackPcm(kOwner, text, &copy));
  fields[12] = "32"; fields[13] = "other";
  ASSERT_TRUE(PackFields(fields, &text)); EXPECT_FALSE(UnpackPcm(kOwner, text, &copy));
}
TEST(GuestClock, SourceReferenceIsNotCallbackArrivalAndCannotPrecedeOrigin) {
  const auto origin = base::TimeTicks() + base::Seconds(10);
  SessionClock clock(origin);
  EXPECT_EQ(1234567u, clock.Map(origin + base::Microseconds(1234567)));
  EXPECT_FALSE(clock.Map(base::TimeTicks()));
  EXPECT_FALSE(clock.Map(origin - base::Microseconds(1)));
}
TEST(GuestClock, ExchangesBoundOffsetAndPreferTightestSample) {
  ClockMapping clock;
  auto first = clock.Observe(1000000, 100, 110, 1000030); ASSERT_TRUE(first);
  EXPECT_EQ(-999910, first->offset_us); EXPECT_LE(first->uncertainty_us, 11u);
  auto second = clock.Observe(2000000, 1000100, 1000100, 2000020); ASSERT_TRUE(second);
  EXPECT_EQ(first->generation, second->generation);
  auto wide = clock.Observe(3000000, 2000100, 2000200, 3000400); ASSERT_TRUE(wide);
  EXPECT_EQ(second->uncertainty_us, wide->uncertainty_us);
}
TEST(GuestClock, DiscontinuityResetsMappingAndInvalidExchangeDoesNot) {
  ClockMapping clock;
  auto a = clock.Observe(1000, 500, 500, 1020); ASSERT_TRUE(a);
  auto b = clock.Observe(2000, 3000, 3000, 2020); ASSERT_TRUE(b);
  EXPECT_GT(b->generation, a->generation);
  EXPECT_FALSE(clock.Observe(4000, 1, 2, 3000));
  EXPECT_FALSE(clock.Observe(1, 10, 20, 2));
}
TEST(GuestClock, CallbackScopesRestoreNestedReferencesAndAreThreadLocal) {
  EXPECT_EQ(nullptr, ScopedSourceReference::Frame());
  SourceReference reference{base::TimeTicks() + base::Seconds(1), 1234567, 0};
  ScopedSourceReference outer(ScopedSourceReference::Kind::kFrame, reference);
  EXPECT_EQ(1234567, ScopedSourceReference::Frame()->source_us);
  {
    ScopedSourceReference inner(ScopedSourceReference::Kind::kAudio,
                                 {reference.reference, 7654321, 1000});
    EXPECT_EQ(1234567, ScopedSourceReference::Frame()->source_us);
    EXPECT_EQ(7654321, ScopedSourceReference::Audio()->source_us);
    EXPECT_EQ(1000u, ScopedSourceReference::Audio()->gap_us);
    std::thread thread([] { EXPECT_EQ(nullptr, ScopedSourceReference::Frame());
                            EXPECT_EQ(nullptr, ScopedSourceReference::Audio()); });
    thread.join();
  }
  EXPECT_EQ(nullptr, ScopedSourceReference::Audio());
}
TEST(GuestAudioOutput, FactorySelectsVirtualDeviceBeforeNativeBackends) {
  base::test::TaskEnvironment tasks;
  const char* previous = getenv("ALLOY_GUEST_RUNTIME");
  const std::optional<std::string> saved = previous ? std::make_optional<std::string>(previous) : std::nullopt;
  ASSERT_EQ(0, setenv("ALLOY_GUEST_RUNTIME", "1", 1));
  auto manager = ::media::AudioManager::CreateForTesting(std::make_unique<::media::TestAudioThread>(false));
  ::media::AudioDeviceInfoAccessorForTests devices(manager.get());
  EXPECT_EQ("AlloyGuestAppOnly", manager->GetName());
  EXPECT_TRUE(devices.HasAudioOutputDevices()); EXPECT_FALSE(devices.HasAudioInputDevices());
  ::media::AudioDeviceDescriptions output, input;
  devices.GetAudioOutputDeviceDescriptions(&output);
  devices.GetAudioInputDeviceDescriptions(&input);
  EXPECT_EQ(1u, output.size()); EXPECT_TRUE(input.empty());
  ::media::AudioParameters params(::media::AudioParameters::AUDIO_PCM_LOW_LATENCY,
      ::media::ChannelLayoutConfig::Stereo(), 48000, 480);
  EXPECT_EQ(nullptr, manager->MakeAudioInputStream(params,
      ::media::AudioDeviceDescription::kDefaultDeviceId, base::DoNothing()));
  EXPECT_EQ(nullptr, manager->MakeAudioOutputStream(params, "native-speakers", base::DoNothing()));
  auto* stream = manager->MakeAudioOutputStream(params,
      ::media::AudioDeviceDescription::kDefaultDeviceId, base::DoNothing());
  ASSERT_NE(nullptr, stream); EXPECT_TRUE(stream->Open()); stream->Close();
  EXPECT_TRUE(manager->Shutdown()); manager.reset();
  if (saved) EXPECT_EQ(0, setenv("ALLOY_GUEST_RUNTIME", saved->c_str(), 1));
  else EXPECT_EQ(0, unsetenv("ALLOY_GUEST_RUNTIME"));
}
struct TimedPicture {
  uint64_t time;
  uint64_t GetReferenceTimeUs() const { return time; }
};
TEST(GuestPresentation, MissingPicturesCannotPromoteAFutureFlash) {
  TimedPicture previous{78126357}, flash{78193023};
  TimedPicture* current = &previous;
  std::deque<TimedPicture*> queue{&flash};
  alloy::reference::SelectPicture(queue, current, 78160057);
  EXPECT_EQ(&previous, current);
  ASSERT_EQ(1u, queue.size());
  alloy::reference::SelectPicture(queue, current, flash.time);
  EXPECT_EQ(&flash, current); EXPECT_TRUE(queue.empty());
}
TEST(GuestPresentation, TargetKeepsAnUnlatchedRefreshWithinPhaseUncertainty) {
  alloy::reference::PresentationClock clock;
  clock.Observe(10000, 10000000, 1, 1, 100, true);
  EXPECT_EQ(19900u, clock.Target(19850));
  EXPECT_EQ(20050u, clock.Target(20050));
  EXPECT_EQ(29900u, clock.Target(20101));
  clock.Latched(19950);
  EXPECT_EQ(29900u, clock.Target(20050));
}
TEST(GuestPresentation, StartupWaitsForFirstDuePictureAndDrainsOnlyDueOnes) {
  TimedPicture a{100}, b{200}, c{300};
  TimedPicture* current = nullptr;
  std::deque<TimedPicture*> queue{&a, &b, &c};
  alloy::reference::SelectPicture(queue, current, 99);
  EXPECT_EQ(nullptr, current); EXPECT_EQ(3u, queue.size());
  alloy::reference::SelectPicture(queue, current, 250);
  EXPECT_EQ(&b, current); ASSERT_EQ(1u, queue.size());
  EXPECT_EQ(&c, queue.front());
}
TEST(GuestPresentation, VirtualDisplayTakesLatestAdmissionWithoutAReferenceDeadline) {
  TimedPicture older{1080000}, newer{1097000};
  TimedPicture* current = nullptr;
  std::deque<TimedPicture*> queue{&older, &newer};
  alloy::reference::SelectLatestAdmission(queue, current);
  EXPECT_EQ(&newer, current);
  EXPECT_TRUE(queue.empty());
  alloy::reference::SelectLatestAdmission(queue, current);
  EXPECT_EQ(&newer, current);
}
TEST(GuestPresentation, VirtualDisplayLatencyUsesAppPublicationAndAdmission) {
  alloy::reference::PictureLatency latency;
  latency.ObserveAdmission(1000000, 1002100);
  latency.ObserveAdmission(1050000, 1052500);
  latency.ObserveAdmission(1100000, 1101100);
  EXPECT_EQ(3u, latency.observations());
  EXPECT_EQ(2100u, latency.delay_us());
}
TEST(GuestPresentation, PictureLatencyMeasuresFeedbackWithoutHoldingPictures) {
  constexpr int64_t offset = -1000000000000LL;
  constexpr uint64_t picture = 2000000, path_latency = 1500;
  const uint64_t due_at = 1000000000000ULL + picture;
  EXPECT_EQ(picture, alloy::reference::PresentationReference(due_at, offset, 0));
  alloy::reference::PictureLatency latency;
  latency.Observe(picture, due_at - 1000, due_at + path_latency, offset);
  EXPECT_EQ(path_latency, latency.delay_us());
  EXPECT_EQ(0, alloy::reference::PictureDeadlineWait(picture, due_at, offset, 0));
  EXPECT_EQ(0u, alloy::reference::PresentationReference(10, -20, 0));
}
TEST(GuestPresentation, PictureLatencyTracksRecentPresentationsNotHeldFrontAge) {
  alloy::reference::PictureLatency latency;
  EXPECT_EQ(0u, latency.delay_us());
  latency.Observe(100, 99, 101, 0);
  latency.Observe(200, 199, 202, 0);
  latency.Observe(300, 299, 100300, 0);
  EXPECT_EQ(2u, latency.delay_us());
  for (int i = 0; i < 120; ++i) latency.Observe(1000, 999, 1007, 0);
  EXPECT_EQ(7u, latency.delay_us());
  EXPECT_EQ(123u, latency.observations());
}
TEST(GuestPresentation, OverdueStartupPicturesAreCountedSeparatelyFromLatency) {
  alloy::reference::PictureLatency latency;
  latency.Observe(100, 78000, 78371, 0);
  latency.Observe(200, 49000, 50034, 0);
  EXPECT_EQ(0u, latency.delay_us());
  EXPECT_EQ(2u, latency.late_arrivals());
  latency.Observe(100000, 99000, 100800, 0);
  EXPECT_EQ(800u, latency.delay_us());
}
TEST(GuestPresentation, RecordingKeepsPositiveReferenceGapsWithinOneSourceGeneration) {
  constexpr uint64_t origin = 1860163;
  EXPECT_EQ(0u, alloy::reference::RecordingSamplePosition(origin, origin, 48000));
  EXPECT_EQ(480u, alloy::reference::RecordingSamplePosition(origin + 10000, origin, 48000));
  // A source sample counter can remain contiguous across a timestamp jump.
  // The recorder must honor the timestamp without dropping samples.
  EXPECT_EQ(1440u, alloy::reference::RecordingSamplePosition(origin + 30000, origin, 48000));
}
TEST(GuestPresentation, RecorderAcceptsPacketsLessThanOneSampleEarly) {
  constexpr uint64_t origin = 1860163, boundary = origin + 10000;
  using alloy::reference::RecordingTarget;
  EXPECT_EQ(480u, RecordingTarget(boundary, origin, 48000, 480));
  for (uint64_t early : {1u, 10u, 20u})
    EXPECT_EQ(480u, RecordingTarget(boundary - early, origin, 48000, 480)) << early;
  // One sample is 20.83 us: 21 us early overlaps, and so does exactly one sample.
  EXPECT_EQ(478u, RecordingTarget(boundary - 21, origin, 48000, 480));
  EXPECT_EQ(480u, RecordingTarget(boundary, origin, 48000, 481));
  EXPECT_EQ(0u, RecordingTarget(origin - 1, origin, 48000, 480));
}
TEST(GuestPresentation, RecorderKeepsLatePacketsAndGapsUnchanged) {
  constexpr uint64_t origin = 1860163;
  for (uint64_t late : {0u, 1u, 10u, 11u, 20u, 21u, 20000u}) {
    const uint64_t reference = origin + 10000 + late;
    EXPECT_EQ(alloy::reference::RecordingSamplePosition(reference, origin, 48000),
              alloy::reference::RecordingTarget(reference, origin, 48000, 480)) << late;
  }
  constexpr auto max = std::numeric_limits<uint64_t>::max();
  EXPECT_EQ(max, alloy::reference::RecordingTarget(max, 0, 1000001, 0));
  EXPECT_EQ(0u, alloy::reference::RecordingTarget(0, 0, 48000, max));
}
TEST(GuestPresentation, RecorderFollowsContiguousMicrosecondReferencesAtAnyPhase) {
  for (const uint32_t rate : {8000u, 44100u, 48000u, 96000u}) {
    for (uint64_t phase : {0u, 1u, 250000u, 999999u}) {  // Millionths of a microsecond.
      uint64_t cursor = 0;
      const auto reference = [&](uint64_t frame) {
        return 1000 + (phase + frame * 1000000 * 1000000 / rate) / 1000000;
      };
      for (int packet = 0; packet < 2000; ++packet) {
        ASSERT_EQ(cursor, alloy::reference::RecordingTarget(reference(cursor), reference(0), rate, cursor))
            << rate << " " << phase << " " << packet;
        cursor += 441;
      }
    }
  }
}
TEST(GuestPresentation, RecorderUsesAdmissionIntervalsEvenWhenPictureReferencesStep) {
  alloy::reference::PictureAdmissionTimeline timeline;
  uint64_t pts = 0;
  struct Admission { uint64_t ready_app_us, compositor_us; };
  const Admission first{1000000, 2000000}, second{1016610, 2016667},
      stepped{1033560, 2066667}, backwards{1033000, 2083333}, later{1083512, 2100000};
  EXPECT_TRUE(timeline.Accept(first, &pts)); EXPECT_EQ(0u, pts);
  EXPECT_TRUE(timeline.Accept(second, &pts)); EXPECT_EQ(16610u, pts);
  EXPECT_FALSE(timeline.Accept(second, &pts));
  EXPECT_TRUE(timeline.Accept(stepped, &pts)); EXPECT_EQ(33560u, pts);
  EXPECT_FALSE(timeline.Accept(backwards, &pts));
  EXPECT_TRUE(timeline.Accept(later, &pts)); EXPECT_EQ(83512u, pts);
  EXPECT_EQ(1000000u, timeline.origin_us());
}
TEST(GuestPresentation, NativeStoppedPositionWithQueuedAudioRequiresStart) {
  EXPECT_FALSE(alloy::reference::AudioNeedsStart(true, 7680, 11520));
  EXPECT_FALSE(alloy::reference::AudioNeedsStart(false, 7680, 7680));
  EXPECT_FALSE(alloy::reference::AudioNeedsStart(false, 7680, 7600));
  EXPECT_TRUE(alloy::reference::AudioNeedsStart(false, 7680, 11520));
}
TEST(GuestPresentation, LiveUnderflowWaitsForCurrentNativeTimingAndExplicitCompletion) {
  alloy::reference::LiveAudioUnderflow underflow;
  auto clock = [] { return uint64_t{123}; };
  underflow.Submitted(7680, false);  // Priming silence.
  underflow.Notify(7680, clock);
  EXPECT_FALSE(underflow.ConfirmStopped(false, 7680));
  underflow.Submitted(3840, true);
  underflow.Notify(7680, clock);   // Delayed priming notification.
  underflow.Notify(-1, clock);     // No index available.
  underflow.Notify(15360, clock);  // Not submitted by this producer yet.
  EXPECT_FALSE(underflow.ConfirmStopped(false, 11520));
  underflow.Notify(11520, clock);
  EXPECT_EQ(1u, underflow.episodes());
  EXPECT_FALSE(underflow.ConfirmStopped(false, 11519));
  EXPECT_FALSE(underflow.ConfirmStopped(true, 11520));
  auto event = underflow.ConfirmStopped(false, 11520);
  ASSERT_TRUE(event);
  EXPECT_EQ(11520, event->index);
  EXPECT_EQ(123u, event->app_us);
  EXPECT_TRUE(underflow.Complete(11520));
  EXPECT_FALSE(underflow.Notify(11520, clock));
  EXPECT_EQ(1u, underflow.episodes());
  EXPECT_FALSE(underflow.ConfirmStopped(false, 11520));
  underflow.Submitted(3840, true);
  underflow.Notify(15360, clock);
  underflow.Reset();              // Drain, source boundary or sink change.
  EXPECT_FALSE(underflow.ConfirmStopped(false, 15360));
  underflow.Submitted(3840, true);
  underflow.Notify(15360, clock);  // Notification from the previous lifetime.
  EXPECT_FALSE(underflow.ConfirmStopped(false, 19200));
  underflow.Notify(19200, clock);
  underflow.Submitted(3840, true);
  underflow.Submitted(3840, true);  // Submitted bytes do not imply alignment.
  EXPECT_TRUE(underflow.ConfirmStopped(false, 19200));
  underflow.Notify(26880, clock);
  EXPECT_EQ(4u, underflow.episodes());  // Notifications need not wait for a timing sample.
  EXPECT_FALSE(underflow.Complete(19200));  // Cannot clear a newer underrun.
  EXPECT_TRUE(underflow.ConfirmStopped(false, 26880));
  EXPECT_TRUE(underflow.Complete(26880));
  ASSERT_TRUE(underflow.last());
  EXPECT_EQ(26880, underflow.last()->index);
  EXPECT_FALSE(underflow.ConfirmStopped(false, 26880));
}
TEST(GuestPresentation, AnOlderUnderrunCannotAuthorizeAShedAfterPlaybackHasAdvanced) {
  alloy::reference::LiveAudioUnderflow underflow;
  underflow.Submitted(7680, false);
  underflow.Submitted(7680, true);
  ASSERT_TRUE(underflow.Notify(11520, [] { return uint64_t{123}; }));
  EXPECT_FALSE(underflow.ConfirmStopped(true, 15360));
  EXPECT_FALSE(underflow.pending());
  EXPECT_FALSE(underflow.ConfirmStopped(false, 15360));
}
TEST(GuestPresentation, SameLifetimeSourceGapKeepsIndexedStopForNextTrigger) {
  using alloy::reference::ShouldResetLiveUnderflow;
  alloy::reference::LiveAudioUnderflow underflow;
  alloy::reference::LiveAudioRecovery recovery;
  const auto clock = [] { return uint64_t{123}; };
  underflow.Submitted(7680, false);
  underflow.Submitted(3840, true);
  ASSERT_TRUE(underflow.Notify(11520, clock));
  ASSERT_TRUE(recovery.ShouldTrigger(false, 11520, 15360, 11520));
  ASSERT_TRUE(underflow.Complete(11520));

  underflow.Submitted(3840, true);
  ASSERT_TRUE(underflow.Notify(15360, clock));
  if (ShouldResetLiveUnderflow(true, false)) underflow.Reset();
  ASSERT_TRUE(underflow.last());
  EXPECT_EQ(15360, underflow.last()->index);
  EXPECT_TRUE(underflow.ConfirmStopped(false, 15360));
  underflow.Submitted(3840, true);
  EXPECT_TRUE(recovery.ShouldTrigger(false, 15360, 19200, underflow.last()->index));
  EXPECT_FALSE(recovery.ShouldTrigger(false, 15360, 19200, underflow.last()->index));
  EXPECT_TRUE(ShouldResetLiveUnderflow(true, true));
}
TEST(GuestPresentation, LiveDepthCountsOnlyOneContiguousGeneration) {
  alloy::reference::LiveAudioRun run(4);
  EXPECT_TRUE(run.Include(4, 960, 1000000, 240, 0));
  EXPECT_TRUE(run.Include(4, 1200, 1005000, 480, 0));
  EXPECT_FALSE(run.Include(5, 1680, 1015000, 480, 0));
  EXPECT_FALSE(run.Include(4, 1681, 1015000, 480, 0));
  EXPECT_FALSE(run.Include(4, 1680, 1015000, 480, 1000));
  EXPECT_FALSE(run.Include(4, 1680, 1016000, 480, 0));
  EXPECT_TRUE(run.Include(4, 1680, 1015001, 360, 0));
  EXPECT_EQ(1080u, run.frames());
  EXPECT_EQ(1007500u, alloy::reference::AudioFrameReference(1000000, 360));
}
TEST(ReferenceAudioBacklog, StallBurstShedsBackToOriginalDeadline) {
  alloy::reference::LiveAudioBacklog backlog;
  constexpr size_t kPacket = 480;
  constexpr int64_t kTargetUs = 30'000, kStallUs = 375'000;
  // The empty device has 20 ms of writable space. It can take two packets
  // from the burst immediately, then app and Pulse progress at the same rate.
  int64_t app_us = 2'000'000 + kTargetUs + kStallUs;
  int64_t source_us = 2'000'000;
  int64_t sink_us = 0;
  size_t queued_frames = kStallUs * 48 / 1000 + kPacket;
  BufferedLiveAudio audio;
  auto source_frame = [](auto us) { return (us - BufferedLiveAudio::kOrigin) * 48 / 1000; };
  for (unsigned i = 0; i <= 100; ++i) {
    audio.Submit(i * kPacket, 1);
    audio.Match(BufferedLiveAudio::kOrigin + kTargetUs + i * 10'000, i * kPacket);
  }
  ASSERT_EQ(audio.Setpoint(), kTargetUs);
  // The last warmup packet is the first one already played as the burst starts.
  source_us += 10'000;
  app_us += 10'000;
  const auto burst_at = app_us;
  size_t sheds = 0, written = 101 * kPacket, playhead = written;
  std::optional<size_t> retained;
  bool played_retained = false;
  for (int i = 0; i < 50; ++i) {
    constexpr int64_t kOffset = -500'000;
    const auto projected = backlog.ProjectedLatency(app_us, kOffset, sink_us, source_us + kOffset);
    const auto cut = backlog.Excess(app_us, audio.Setpoint(), projected, queued_frames);
    const size_t skip = cut ? cut->frames : 0;
    if (cut) {
      ++sheds;
      source_us += skip * 1000 / 48;
      queued_frames -= skip;
      EXPECT_EQ(app_us, burst_at + 200'000);
      EXPECT_NEAR(app_us + sink_us - source_us, kTargetUs, 2'000);
      audio.SameRouteDiscontinuity();
      retained = written;
    }
    // The 375 ms burst is not an integer number of packets. Its available
    // tail may therefore be shorter than a packet after a partial trim.
    const auto submitting = std::min(queued_frames, kPacket - skip % kPacket);
    ASSERT_GT(submitting, 0u);
    audio.Submit(source_frame(source_us), 1, submitting);
    written += submitting;
    source_us += submitting * 1000 / 48;
    sink_us += submitting * 1000 / 48;
    queued_frames -= submitting;
    if (sink_us > 10'000) {
      app_us += 10'000;
      sink_us -= 10'000;
      queued_frames += kPacket;
      playhead += kPacket;
      if (playhead == retained) {
        const auto sample = audio.PlayedSource(playhead);
        ASSERT_TRUE(sample);
        EXPECT_NEAR(app_us - BufferedLiveAudio::kOrigin - *sample / BufferedLiveAudio::kFramesPerUs,
                    kTargetUs, 2'000);
        EXPECT_DOUBLE_EQ(audio.Match(app_us, playhead), 1);
        played_retained = true;
      }
    }
    EXPECT_EQ(audio.Setpoint(), kTargetUs);
  }
  EXPECT_EQ(1u, sheds);
  EXPECT_TRUE(played_retained);
}
TEST(ReferenceAudioBacklog, UnreachableDeadlineShedsLargestSafeCut) {
  using alloy::reference::LiveAudioBacklog;
  LiveAudioBacklog backlog;
  constexpr double kTargetUs = 10'286.5, kProjectedUs = 610'800;
  constexpr size_t kAvailable = 28'800;
  EXPECT_FALSE(backlog.Excess(1'000'000, kTargetUs, kProjectedUs, kAvailable));
  EXPECT_FALSE(backlog.Excess(1'199'999, kTargetUs, kProjectedUs, kAvailable));
  EXPECT_FALSE(backlog.Excess(1'200'000, kTargetUs, kProjectedUs, 1));
  const auto cut = backlog.Excess(1'200'001, kTargetUs, kProjectedUs, kAvailable);
  ASSERT_TRUE(cut);
  EXPECT_EQ(28'825u, cut->requested_frames);
  EXPECT_EQ(28'799u, cut->frames);
  EXPECT_NEAR(kProjectedUs - alloy::reference::AudioFrameReference(0, cut->frames), kTargetUs, 2'000);
  EXPECT_FALSE(backlog.Excess(1'200'002, kTargetUs, kProjectedUs, kAvailable));
}
TEST(GuestPresentation, LiveCatchUpCrossfadePreservesStereoAndEndsAcrossPackets) {
  alloy::reference::LiveAudioSplice splice;
  splice.Begin({1.0f, -1.0f});
  std::array<float, 2> first{0.0f, 0.5f};
  splice.Apply(first.data(), 1);
  EXPECT_FLOAT_EQ(1.0f, first[0]);
  EXPECT_FLOAT_EQ(-1.0f, first[1]);
  std::array<float, 480> rest{};
  for (size_t frame = 0; frame < rest.size() / 2; ++frame) rest[2 * frame + 1] = 0.5f;
  splice.Apply(rest.data(), rest.size() / 2);
  EXPECT_GT(rest[0], 0.0f);
  EXPECT_LT(rest[1], 0.5f);
  EXPECT_FLOAT_EQ(0.0f, rest[476]);
  EXPECT_FLOAT_EQ(0.5f, rest[477]);
  EXPECT_FLOAT_EQ(0.5f, rest[479]);
  splice.Begin({-0.5f, 1.0f});
  splice.Reset();
  splice.Apply(first.data(), 1);
  EXPECT_FLOAT_EQ(1.0f, first[0]);
  EXPECT_FLOAT_EQ(-1.0f, first[1]);
}
}  // namespace
}  // namespace alloy::guest::media
