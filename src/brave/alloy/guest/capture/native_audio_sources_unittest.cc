// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/native_audio_sources.h"

#include <array>
#include <vector>

#include "base/functional/bind.h"
#include "base/test/task_environment.h"
#include "base/unguessable_token.h"
#include "media/base/audio_glitch_info.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

void DeleteStream(media::AudioInputStream* stream) {
  delete stream;
}

class Receiver : public media::AudioInputStream::AudioInputCallback {
 public:
  void OnData(const media::AudioBus*,
              base::TimeTicks time,
              double,
              const media::AudioGlitchInfo&) override {
    last_time = time;
  }
  void OnError(Error) override { ++errors; }

  base::TimeTicks last_time;
  int errors = 0;
};

TEST(NativeAudioSourcesTest, OnlyRegisteredEndpointsUseNativeStreams) {
  NativeAudioSources sources;
  const auto endpoint = base::UnguessableToken::Create().ToString();
  EXPECT_FALSE(sources.HasSources());
  EXPECT_FALSE(sources.Register("default", 1, kMinAudioCapacity));
  EXPECT_FALSE(sources.Register(endpoint, 3, kMinAudioCapacity));
  ASSERT_TRUE(sources.Register(endpoint, 2, kMinAudioCapacity));
  EXPECT_FALSE(sources.Register(endpoint, 1, kMinAudioCapacity));
  EXPECT_TRUE(sources.HasSources());
  EXPECT_FALSE(sources.Parameters("default").IsValid());
  auto params = sources.Parameters(endpoint);
  ASSERT_TRUE(params.IsValid());
  EXPECT_EQ(params.channels(), 2);
  EXPECT_EQ(params.sample_rate(), 48000);
  EXPECT_EQ(params.frames_per_buffer(), 480);
  EXPECT_EQ(sources.OpenStream("default", params, base::BindOnce(&DeleteStream)),
            nullptr);
  auto bad_params = params;
  bad_params.set_format(media::AudioParameters::AUDIO_FAKE);
  EXPECT_EQ(sources.OpenStream(endpoint, bad_params, base::BindOnce(&DeleteStream)),
            nullptr);
  auto* stream = sources.OpenStream(endpoint, params, base::BindOnce(&DeleteStream));
  ASSERT_NE(stream, nullptr);
  EXPECT_EQ(sources.OpenStream(endpoint, params, base::BindOnce(&DeleteStream)),
            nullptr);
  stream->Close();
}

TEST(NativeAudioSourcesTest, RegisterAppliesTheStartedCapacity) {
  base::test::SingleThreadTaskEnvironment tasks;
  NativeAudioSources sources;
  const auto endpoint = base::UnguessableToken::Create().ToString();
  EXPECT_FALSE(sources.Register(endpoint, 1, kMinAudioCapacity - 1));
  EXPECT_FALSE(sources.Register(endpoint, 1, kMaxAudioCapacity + 1));
  ASSERT_TRUE(sources.Register(endpoint, 1, 24));
  auto* stream = sources.OpenStream(endpoint, sources.Parameters(endpoint),
                                    base::BindOnce(&DeleteStream));
  ASSERT_NE(stream, nullptr);
  ASSERT_EQ(stream->Open(), media::AudioInputStream::OpenOutcome::kSuccess);
  Receiver receiver;
  stream->Start(&receiver);
  const std::array<float, kMicrophonePacketFrames> pcm{};
  const auto first = base::TimeTicks() + base::Seconds(1);
  for (int i = 0; i < 24; ++i) {
    EXPECT_EQ(sources.Push(endpoint, pcm, first + i * base::Milliseconds(10), {}),
              MicrophoneIngressResult::kAccepted);
  }
  EXPECT_EQ(sources.Push(endpoint, pcm, first + base::Milliseconds(240), {}),
            MicrophoneIngressResult::kFull);
  stream->Stop();
  stream->Close();
}

TEST(NativeAudioSourcesTest, RevokingOneGenerationDoesNotAffectAnother) {
  base::test::SingleThreadTaskEnvironment tasks;
  NativeAudioSources sources;
  const auto first = base::UnguessableToken::Create().ToString();
  const auto next = base::UnguessableToken::Create().ToString();
  ASSERT_TRUE(sources.Register(first, 1, kMinAudioCapacity));
  ASSERT_TRUE(sources.Register(next, 1, kMinAudioCapacity));
  auto* first_stream = sources.OpenStream(first, sources.Parameters(first),
                                          base::BindOnce(&DeleteStream));
  auto* next_stream = sources.OpenStream(next, sources.Parameters(next),
                                         base::BindOnce(&DeleteStream));
  ASSERT_NE(first_stream, nullptr);
  ASSERT_NE(next_stream, nullptr);
  using Outcome = media::AudioInputStream::OpenOutcome;
  ASSERT_EQ(first_stream->Open(), Outcome::kSuccess);
  ASSERT_EQ(next_stream->Open(), Outcome::kSuccess);
  Receiver first_receiver, next_receiver;
  first_stream->Start(&first_receiver);
  next_stream->Start(&next_receiver);
  const std::array<float, 480> pcm{};
  const auto time = base::TimeTicks() + base::Seconds(1);
  ASSERT_EQ(sources.Push(first, pcm, time, {}),
             MicrophoneIngressResult::kAccepted);
  tasks.RunUntilIdle();
  sources.Revoke(first);
  sources.Revoke(first);
  EXPECT_EQ(sources.Push(first, pcm, time + base::Seconds(1), {}),
            MicrophoneIngressResult::kEnded);
  EXPECT_FALSE(sources.Parameters(first).IsValid());
  EXPECT_EQ(first_receiver.errors, 1);
  EXPECT_EQ(first_receiver.last_time, time);
  first_stream->Close();
  EXPECT_EQ(sources.Push(next, pcm, time, {}),
             MicrophoneIngressResult::kAccepted);
  tasks.RunUntilIdle();
  EXPECT_EQ(next_receiver.last_time, time);
  EXPECT_EQ(next_receiver.errors, 0);
  next_stream->Close();
  sources.Revoke(next);
  EXPECT_FALSE(sources.HasSources());
}

TEST(NativeAudioSourcesTest, SignalsRecordingNotOpeningAndEndsOnce) {
  NativeAudioSources sources;
  std::vector<char> events;
  const auto mark = [](std::vector<char>* events, char event) {
    events->push_back(event);
  };
  using Outcome = media::AudioInputStream::OpenOutcome;
  for (bool start : {false, true}) {
    events.clear();
    const auto endpoint = base::UnguessableToken::Create().ToString();
    ASSERT_TRUE(sources.Register(endpoint, 1, kMinAudioCapacity,
                                 {base::BindOnce(mark, &events, 'S'),
                                  base::BindOnce(mark, &events, 'E')}));
    auto* stream = sources.OpenStream(endpoint, sources.Parameters(endpoint),
                                      base::BindOnce(&DeleteStream));
    ASSERT_NE(stream, nullptr);
    EXPECT_EQ(stream->Open(), Outcome::kSuccess);
    EXPECT_TRUE(events.empty());
    Receiver receiver;
    if (start) {
      stream->Start(&receiver);
      EXPECT_EQ(events, (std::vector<char>{'S'}));
      stream->Stop();
      EXPECT_EQ(events, (std::vector<char>{'S', 'E'}));
    }
    stream->Close();
    sources.Revoke(endpoint);
    EXPECT_EQ(events, start ? (std::vector<char>{'S', 'E'})
                            : (std::vector<char>{'E'}));
  }
}

// Clarification 3: the app's mute is pushed to the stream's subscribers at
// once, and a mute set before the stream opens applies when it does.
TEST(NativeAudioSourcesTest, MuteIsPushedAndKeptForALaterStream) {
  base::test::SingleThreadTaskEnvironment tasks;
  NativeAudioSources sources;
  const auto endpoint = base::UnguessableToken::Create().ToString();
  EXPECT_FALSE(sources.SetMuted(endpoint, true));
  ASSERT_TRUE(sources.Register(endpoint, 1, kMinAudioCapacity));
  EXPECT_TRUE(sources.SetMuted(endpoint, true));
  auto* stream = sources.OpenStream(endpoint, sources.Parameters(endpoint),
                                    base::BindOnce(&DeleteStream));
  ASSERT_TRUE(stream);
  EXPECT_TRUE(stream->IsMuted());
  std::vector<bool> pushed;
  auto subscription = stream->AddMuteStateChangeCallback(
      base::BindRepeating([](std::vector<bool>* out, bool muted) {
        out->push_back(muted);
      }, &pushed));
  ASSERT_TRUE(subscription);
  EXPECT_TRUE(sources.SetMuted(endpoint, false));
  EXPECT_TRUE(sources.SetMuted(endpoint, false));
  EXPECT_EQ(std::vector<bool>{false}, pushed);
  EXPECT_FALSE(stream->IsMuted());
  subscription.reset();
  stream->Close();
}

}  // namespace
}  // namespace alloy::capture
