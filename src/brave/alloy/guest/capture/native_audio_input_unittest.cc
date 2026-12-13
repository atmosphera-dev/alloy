// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/native_audio_input.h"

#include <algorithm>
#include <array>
#include <limits>
#include <vector>

#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/run_loop.h"
#include "base/task/sequenced_task_runner.h"
#include "base/test/task_environment.h"
#include "media/base/audio_bus.h"
#include "media/base/audio_glitch_info.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

using Error = media::AudioInputStream::AudioInputCallback::Error;
using OpenOutcome = media::AudioInputStream::OpenOutcome;

class PcmReceiver : public media::AudioInputStream::AudioInputCallback {
 public:
  void OnData(const media::AudioBus* source,
              base::TimeTicks first_sample_time,
              double volume,
              const media::AudioGlitchInfo& glitch) override {
    times.push_back(first_sample_time);
    gaps.push_back(glitch);
    planes.clear();
    for (int channel = 0; channel < source->channels(); ++channel) {
      auto plane = source->channel(channel);
      planes.emplace_back(plane.begin(), plane.end());
    }
  }

  void OnError(Error error) override { errors.push_back(error); }

  std::vector<base::TimeTicks> times;
  std::vector<media::AudioGlitchInfo> gaps;
  std::vector<std::vector<float>> planes;
  std::vector<Error> errors;
};

class NativeAudioInputTest : public testing::Test {
 protected:
  base::test::SingleThreadTaskEnvironment tasks_;
  PcmReceiver receiver_;
};

TEST_F(NativeAudioInputTest, DeliveredPlanesTimeAndGapsAreFromTheApp) {
  NativeAudioInput stream(2, kMinAudioCapacity, base::DoNothing());
  ASSERT_EQ(stream.Open(), OpenOutcome::kSuccess);
  stream.Start(&receiver_);

  std::array<float, 2 * kMicrophonePacketFrames> pcm;
  std::ranges::fill(base::span(pcm).first<kMicrophonePacketFrames>(), 0.25f);
  std::ranges::fill(base::span(pcm).last<kMicrophonePacketFrames>(), -0.5f);
  const auto first = base::TimeTicks() + base::Seconds(1);
  const auto second = first + base::Milliseconds(40);
  const media::AudioGlitchInfo gap{.duration = base::Milliseconds(30),
                                   .count = 1};
  ASSERT_EQ(stream.PushPacket(pcm, first, {}), MicrophoneIngressResult::kAccepted);
  ASSERT_EQ(stream.PushPacket(pcm, second, gap), MicrophoneIngressResult::kAccepted);
  tasks_.RunUntilIdle();
  EXPECT_EQ(receiver_.times, (std::vector<base::TimeTicks>{first, second}));
  EXPECT_EQ(receiver_.gaps.back().duration, gap.duration);
  EXPECT_EQ(receiver_.gaps.back().count, gap.count);
  EXPECT_EQ(receiver_.planes,
            (std::vector<std::vector<float>>{
                std::vector<float>(kMicrophonePacketFrames, 0.25f),
                std::vector<float>(kMicrophonePacketFrames, -0.5f)}));
  stream.Stop();
}

TEST_F(NativeAudioInputTest, InvalidAndOutOfOrderPacketsDoNotAdvanceTime) {
  NativeAudioInput stream(1, kMinAudioCapacity, base::DoNothing());
  ASSERT_EQ(stream.Open(), OpenOutcome::kSuccess);
  stream.Start(&receiver_);

  std::array<float, kMicrophonePacketFrames> pcm{};
  const auto first = base::TimeTicks() + base::Seconds(1);
  const auto second = first + base::Milliseconds(10);
  constexpr auto kInvalid = MicrophoneIngressResult::kRejectedInvalid;
  constexpr auto kAccepted = MicrophoneIngressResult::kAccepted;
  EXPECT_EQ(stream.PushPacket(pcm, {}, {}), kInvalid);
  EXPECT_EQ(stream.PushPacket(
                base::span(pcm).first<kMicrophonePacketFrames - 1>(), second, {}),
            kInvalid);
  pcm[0] = std::numeric_limits<float>::quiet_NaN();
  EXPECT_EQ(stream.PushPacket(pcm, second, {}), kInvalid);
  pcm[0] = 0.0f;
  EXPECT_EQ(stream.PushPacket(pcm, first, {}), kAccepted);
  EXPECT_EQ(stream.PushPacket(pcm, first, {}), kInvalid);
  EXPECT_EQ(stream.PushPacket(pcm, second, {.duration = base::Milliseconds(10)}),
            kInvalid);
  EXPECT_EQ(stream.PushPacket(pcm, second, {}), kAccepted);
  tasks_.RunUntilIdle();
  EXPECT_EQ(receiver_.times, (std::vector<base::TimeTicks>{first, second}));
  stream.Stop();
}

TEST_F(NativeAudioInputTest, EightIngressPacketsThenFullAndDrainReopensSlot) {
  using enum MicrophoneIngressResult;
  NativeAudioInput stream(1, kMinAudioCapacity, base::DoNothing());
  ASSERT_EQ(stream.Open(), OpenOutcome::kSuccess);
  stream.Start(&receiver_);
  const std::array<float, kMicrophonePacketFrames> pcm{};
  const auto first = base::TimeTicks() + base::Seconds(1);
  constexpr auto kPacketTime = base::Milliseconds(10);
  std::vector<base::TimeTicks> expected;
  for (int i = 0; i < 8; ++i) {
    expected.push_back(first + i * kPacketTime);
    EXPECT_EQ(stream.PushPacket(pcm, expected.back(), {}), kAccepted);
  }
  EXPECT_EQ(stream.PushPacket(pcm, first + 8 * kPacketTime, {}), kFull);
  EXPECT_TRUE(receiver_.times.empty());

  base::RunLoop first_drain;
  base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, first_drain.QuitClosure());
  first_drain.Run();
  EXPECT_EQ(receiver_.times, std::vector{first});
  expected.push_back(first + 9 * kPacketTime);
  // The browser attaches the ninth packet's gap to the next submission.
  EXPECT_EQ(stream.PushPacket(pcm, expected.back(), {kPacketTime, 1}),
            kAccepted);
  tasks_.RunUntilIdle();
  EXPECT_EQ(receiver_.times, expected);
  ASSERT_EQ(receiver_.gaps.size(), expected.size());
  EXPECT_EQ(receiver_.gaps.back().duration, kPacketTime);
  EXPECT_EQ(receiver_.gaps.back().count, 1u);
  stream.Stop();
}

TEST_F(NativeAudioInputTest, CapacityChosenAtStartBoundsIngress) {
  using enum MicrophoneIngressResult;
  const std::array<float, kMicrophonePacketFrames> pcm{};
  const auto first = base::TimeTicks() + base::Seconds(1);
  for (size_t capacity : {size_t{16}, kMaxAudioCapacity}) {
    NativeAudioInput stream(1, capacity, base::DoNothing());
    ASSERT_EQ(stream.Open(), OpenOutcome::kSuccess);
    stream.Start(&receiver_);
    for (size_t i = 0; i < capacity; ++i) {
      EXPECT_EQ(stream.PushPacket(pcm, first + i * base::Milliseconds(10), {}),
                kAccepted)
          << capacity << " " << i;
    }
    EXPECT_EQ(stream.PushPacket(pcm, first + capacity * base::Milliseconds(10),
                                {}),
              kFull);
    stream.Stop();
  }
}

TEST_F(NativeAudioInputTest, RevokeDisconnectsOriginalReceiverOnce) {
  int ended = 0;
  NativeAudioInput stream(
      1, kMinAudioCapacity, base::DoNothing(),
      {.ended = base::BindOnce([](int* ended) { ++*ended; }, &ended)});
  ASSERT_EQ(stream.Open(), OpenOutcome::kSuccess);
  stream.Start(&receiver_);
  const std::array<float, kMicrophonePacketFrames> pcm{};
  const auto first = base::TimeTicks() + base::Seconds(1);
  EXPECT_EQ(stream.PushPacket(pcm, first, {}), MicrophoneIngressResult::kAccepted);
  stream.Revoke();
  stream.Revoke();
  EXPECT_EQ(stream.PushPacket(pcm, first + base::Milliseconds(10), {}),
             MicrophoneIngressResult::kEnded);
  stream.Close();
  tasks_.RunUntilIdle();
  EXPECT_EQ(ended, 1);
  EXPECT_EQ(receiver_.errors, (std::vector<Error>{Error::kRuntimeError}));
  EXPECT_TRUE(receiver_.times.empty());
}

TEST_F(NativeAudioInputTest, CloseStopsBeforeReturningOriginalStream) {
  const std::array<float, kMicrophonePacketFrames> pcm{};
  media::AudioInputStream* released = nullptr;
  NativeAudioInput stream(
      1, kMinAudioCapacity, base::BindOnce([](media::AudioInputStream** released,
                          media::AudioInputStream* stream) {
        *released = stream;
        EXPECT_EQ(static_cast<NativeAudioInput*>(stream)->PushPacket(
                      std::array<float, kMicrophonePacketFrames>{},
                      base::TimeTicks() + base::Seconds(2), {}),
                  MicrophoneIngressResult::kEnded);
      }, &released));
  ASSERT_EQ(stream.Open(), OpenOutcome::kSuccess);
  stream.Start(&receiver_);
  EXPECT_EQ(stream.PushPacket(pcm, base::TimeTicks() + base::Seconds(1), {}),
             MicrophoneIngressResult::kAccepted);
  tasks_.RunUntilIdle();
  stream.Close();
  EXPECT_EQ(released, &stream);
  ASSERT_EQ(receiver_.times.size(), 1u);
}

}  // namespace
}  // namespace alloy::capture
