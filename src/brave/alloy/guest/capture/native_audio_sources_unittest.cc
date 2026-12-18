// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/native_audio_sources.h"

#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <vector>

#include "base/check.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/raw_ref.h"
#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "base/unguessable_token.h"
#include "media/base/audio_bus.h"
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

// v3 section 5: the app's playout reference reaches the inputs set to it,
// each packet with the time it is heard, and its marks in their place.
TEST(NativeAudioSourcesTest, PlayoutReferenceReachesItsListeners) {
  NativeAudioSources sources;
  const auto reference = base::UnguessableToken::Create().ToString();
  EXPECT_FALSE(sources.RegisterReference("speaker", 1));
  EXPECT_FALSE(sources.RegisterReference(reference, 3));
  ASSERT_TRUE(sources.RegisterReference(reference, 2));
  std::vector<std::string> events;
  base::TimeTicks audible;
  float right = 0;
  auto listener = sources.ListenToReference(
      reference,
      {base::BindLambdaForTesting(
           [&](const media::AudioBus& bus, base::TimeTicks heard) {
             events.push_back("packet");
             EXPECT_EQ(2, bus.channels());
             EXPECT_EQ(480, bus.frames());
             right = bus.channel(1)[0];
             audible = heard;
           }),
       base::BindLambdaForTesting([&](bool restart) {
         events.push_back(restart ? "restart" : "discontinuity");
       })});
  std::vector<float> pcm(960, 0.25f);
  pcm[480] = 0.5f;
  const auto heard = base::TimeTicks() + base::Seconds(3);
  EXPECT_FALSE(sources.PushReference(reference, base::span(pcm).first(480u),
                                     heard));
  ASSERT_TRUE(sources.MarkReference(reference, false));
  ASSERT_TRUE(sources.PushReference(reference, pcm, heard));
  ASSERT_TRUE(sources.MarkReference(reference, true));
  EXPECT_EQ((std::vector<std::string>{"discontinuity", "packet", "restart"}),
            events);
  EXPECT_EQ(heard, audible);
  EXPECT_EQ(0.5f, right);
  sources.RevokeReference(reference);
  EXPECT_FALSE(sources.PushReference(reference, pcm, heard));
  EXPECT_FALSE(sources.MarkReference(reference, false));
}

// v3 section 5, rule 5: the delay comes from the two timestamps alone.
TEST(NativeAudioSourcesTest, EchoReferenceDelayIsCaptureMinusAudible) {
  const auto audible = base::TimeTicks() + base::Seconds(7);
  EXPECT_EQ(base::Milliseconds(40),
            EchoReferenceDelay(audible + base::Milliseconds(40), audible));
  EXPECT_EQ(base::TimeDelta(), EchoReferenceDelay(audible, audible));
  EXPECT_EQ(base::Milliseconds(-3),
            EchoReferenceDelay(audible - base::Milliseconds(3), audible));
}

std::unique_ptr<media::AudioBus> MonoPacket(float value) {
  auto bus = media::AudioBus::Create(1, 480);
  std::ranges::fill(bus->channel(0), value);
  return bus;
}

// Phase 2C: each packet is released just before the first capture block at
// or after its audible time, with that block's delay, in order.
TEST(NativeAudioSourcesTest, AlignerPairsPacketsWithTheirCaptureBlock) {
  EchoReferenceAligner aligner(8);
  const auto t0 = base::TimeTicks() + base::Seconds(1);
  const auto ms = [](int n) { return base::Milliseconds(n); };
  ASSERT_TRUE(aligner.Add(MonoPacket(1), t0));
  ASSERT_TRUE(aligner.Add(MonoPacket(2), t0 + ms(10)));
  ASSERT_TRUE(aligner.Add(MonoPacket(3), t0 + ms(20)));
  EXPECT_TRUE(aligner.Release(t0 - ms(5)).packets.empty());
  auto first = aligner.Release(t0 + ms(12));
  ASSERT_EQ(2u, first.packets.size());
  EXPECT_FALSE(first.restart);
  EXPECT_EQ(1.0f, first.packets[0].bus->channel(0)[0]);
  EXPECT_EQ(ms(12), first.packets[0].delay);
  EXPECT_EQ(ms(2), first.packets[1].delay);
  auto second = aligner.Release(t0 + ms(22));
  ASSERT_EQ(1u, second.packets.size());
  EXPECT_EQ(3.0f, second.packets[0].bus->channel(0)[0]);
  EXPECT_EQ(ms(2), second.packets[0].delay);
  EXPECT_EQ(0u, aligner.waiting());
}

// A packet whose capture block already went is late: dropped, counted and
// never paired with a later block.
TEST(NativeAudioSourcesTest, AlignerDropsLatePackets) {
  EchoReferenceAligner aligner(8);
  const auto t0 = base::TimeTicks() + base::Seconds(1);
  const auto ms = [](int n) { return base::Milliseconds(n); };
  EXPECT_TRUE(aligner.Release(t0 + ms(30)).packets.empty());
  EXPECT_FALSE(aligner.Add(MonoPacket(1), t0 + ms(20)));
  EXPECT_FALSE(aligner.Add(MonoPacket(2), t0 + ms(30)));
  EXPECT_TRUE(aligner.Add(MonoPacket(3), t0 + ms(31)));
  EXPECT_EQ(2u, aligner.late());
  auto next = aligner.Release(t0 + ms(40));
  ASSERT_EQ(1u, next.packets.size());
  EXPECT_EQ(3.0f, next.packets[0].bus->channel(0)[0]);
}

// A discontinuity marks the next packet; waiting packets of the old timeline
// at or after the new one's time are superseded. Reset() drops what waits
// and restarts the canceller before anything else is released.
TEST(NativeAudioSourcesTest, AlignerKeepsDiscontinuityAndRestartInOrder) {
  EchoReferenceAligner aligner(8);
  const auto t0 = base::TimeTicks() + base::Seconds(1);
  const auto ms = [](int n) { return base::Milliseconds(n); };
  ASSERT_TRUE(aligner.Add(MonoPacket(1), t0));
  ASSERT_TRUE(aligner.Add(MonoPacket(2), t0 + ms(10)));
  ASSERT_TRUE(aligner.Add(MonoPacket(3), t0 + ms(20)));
  aligner.Discontinuity();
  ASSERT_TRUE(aligner.Add(MonoPacket(4), t0 + ms(10)));
  EXPECT_EQ(2u, aligner.superseded());
  auto released = aligner.Release(t0 + ms(15));
  ASSERT_EQ(2u, released.packets.size());
  EXPECT_FALSE(released.packets[0].discontinuity);
  EXPECT_TRUE(released.packets[1].discontinuity);
  EXPECT_EQ(4.0f, released.packets[1].bus->channel(0)[0]);

  ASSERT_TRUE(aligner.Add(MonoPacket(5), t0 + ms(25)));
  aligner.Restart();
  EXPECT_EQ(1u, aligner.cleared());
  ASSERT_TRUE(aligner.Add(MonoPacket(6), t0 + ms(30)));
  auto restarted = aligner.Release(t0 + ms(35));
  EXPECT_TRUE(restarted.restart);
  ASSERT_EQ(1u, restarted.packets.size());
  EXPECT_EQ(6.0f, restarted.packets[0].bus->channel(0)[0]);
  EXPECT_FALSE(aligner.Release(t0 + ms(45)).restart);
}

// Without capture the queue is bounded: the oldest packet goes, counted, and
// the next one follows a discontinuity.
TEST(NativeAudioSourcesTest, AlignerQueueIsBounded) {
  EchoReferenceAligner aligner(2);
  const auto t0 = base::TimeTicks() + base::Seconds(1);
  const auto ms = [](int n) { return base::Milliseconds(n); };
  ASSERT_TRUE(aligner.Add(MonoPacket(1), t0));
  ASSERT_TRUE(aligner.Add(MonoPacket(2), t0 + ms(10)));
  ASSERT_TRUE(aligner.Add(MonoPacket(3), t0 + ms(20)));
  EXPECT_EQ(1u, aligner.overflowed());
  auto released = aligner.Release(t0 + ms(20));
  ASSERT_EQ(2u, released.packets.size());
  EXPECT_TRUE(released.packets[0].discontinuity);
  EXPECT_EQ(2.0f, released.packets[0].bus->channel(0)[0]);
}

// Drives one registered endpoint's open stream, so the switch sees capture.
class CapturedEndpoint {
 public:
  CapturedEndpoint(NativeAudioSources& sources, const std::string& endpoint)
      : sources_(sources), endpoint_(endpoint) {
    stream_ = sources.OpenStream(endpoint, sources.Parameters(endpoint),
                                 base::BindOnce(&DeleteStream));
    CHECK(stream_);
    CHECK(stream_->Open() == media::AudioInputStream::OpenOutcome::kSuccess);
    stream_->Start(&receiver_);
  }
  ~CapturedEndpoint() {
    stream_->Stop();
    stream_->Close();
  }
  void Capture(base::TimeTicks time) {
    const std::array<float, 480> pcm{};
    CHECK(sources_->Push(endpoint_, pcm, time, {}) ==
          MicrophoneIngressResult::kAccepted);
    tasks_.RunUntilIdle();
  }
  base::TimeTicks last_time() const { return receiver_.last_time; }

 private:
  base::test::SingleThreadTaskEnvironment tasks_;
  raw_ref<NativeAudioSources> sources_;
  std::string endpoint_;
  Receiver receiver_;
  raw_ptr<media::AudioInputStream> stream_;
};

// What the switch hands the echo canceller, in order.
struct SinkLog {
  EchoReferenceSwitch::AppSink Sink() {
    return {base::BindLambdaForTesting(
                [this](const media::AudioBus& bus, int rate,
                       base::TimeDelta delay) {
                  EXPECT_EQ(48000, rate);
                  events.push_back("data");
                  delays.push_back(delay);
                  values.push_back(bus.channel(0)[0]);
                }),
            base::BindLambdaForTesting([this](bool restart) {
              events.push_back(restart ? "restart" : "discontinuity");
            })};
  }
  std::vector<std::string> events;
  std::vector<base::TimeDelta> delays;
  std::vector<float> values;
};

// The echo reference switch: native until the app sets a reference, then
// the app's, and back when it is cleared or revoked, also while listening.
// The app's packets reach the canceller paired with capture blocks.
TEST(NativeAudioSourcesTest, EchoReferenceSwitchesWhileListening) {
  NativeAudioSources sources;
  const auto endpoint = base::UnguessableToken::Create().ToString();
  const auto reference = base::UnguessableToken::Create().ToString();
  ASSERT_TRUE(sources.Register(endpoint, 1, kMinAudioCapacity));
  ASSERT_TRUE(sources.RegisterReference(reference, 1));
  EXPECT_FALSE(sources.SetInputReference(endpoint, "missing"));
  CapturedEndpoint capture(sources, endpoint);
  int native_starts = 0;
  int native_stops = 0;
  EchoReferenceSwitch echo(
      sources.GetWeakPtr(), endpoint,
      {base::BindLambdaForTesting([&] { return ++native_starts > 0; }),
       base::BindLambdaForTesting([&] { ++native_stops; })});
  SinkLog log;
  ASSERT_TRUE(echo.Start(log.Sink()));
  EXPECT_EQ(1, native_starts);
  EXPECT_TRUE(echo.app_reference().empty());
  const std::vector<float> pcm(480, 0.1f);
  const auto t0 = base::TimeTicks() + base::Seconds(1);
  const auto ms = [](int n) { return base::Milliseconds(n); };
  ASSERT_TRUE(sources.PushReference(reference, pcm, t0));
  capture.Capture(t0 + ms(5));
  EXPECT_TRUE(log.events.empty());

  ASSERT_TRUE(sources.SetInputReference(endpoint, reference));
  EXPECT_EQ(1, native_stops);
  EXPECT_EQ(reference, echo.app_reference());
  ASSERT_TRUE(sources.PushReference(reference, pcm, t0 + ms(10)));
  EXPECT_TRUE(log.events.empty());  // Not before its capture block.
  capture.Capture(t0 + ms(15));
  EXPECT_EQ((std::vector<std::string>{"discontinuity", "data"}), log.events);
  EXPECT_EQ(std::vector{ms(5)}, log.delays);
  EXPECT_EQ(t0 + ms(15), capture.last_time());

  ASSERT_TRUE(sources.SetInputReference(endpoint, ""));
  EXPECT_EQ(2, native_starts);
  EXPECT_TRUE(echo.app_reference().empty());
  ASSERT_TRUE(sources.PushReference(reference, pcm, t0 + ms(20)));
  capture.Capture(t0 + ms(25));
  EXPECT_EQ(2u, log.events.size());

  ASSERT_TRUE(sources.SetInputReference(endpoint, reference));
  sources.RevokeReference(reference);
  EXPECT_EQ(3, native_starts);
  echo.Stop();
  EXPECT_EQ(3, native_stops);
}

// Phase 2C: the canceller gets the app's packets paired with each capture
// block (delay = capture - audible), a late packet never, and Reset() and
// DISCONTINUITY in their place.
TEST(NativeAudioSourcesTest, EchoReferencePairsWithCaptureBlocks) {
  NativeAudioSources sources;
  const auto endpoint = base::UnguessableToken::Create().ToString();
  const auto reference = base::UnguessableToken::Create().ToString();
  ASSERT_TRUE(sources.Register(endpoint, 1, kMinAudioCapacity));
  ASSERT_TRUE(sources.RegisterReference(reference, 1));
  ASSERT_TRUE(sources.SetInputReference(endpoint, reference));
  CapturedEndpoint capture(sources, endpoint);
  EchoReferenceSwitch echo(sources.GetWeakPtr(), endpoint,
                           {base::BindRepeating([] { return true; }),
                            base::DoNothing()});
  SinkLog log;
  ASSERT_TRUE(echo.Start(log.Sink()));
  const auto t0 = base::TimeTicks() + base::Seconds(1);
  const auto ms = [](int n) { return base::Milliseconds(n); };
  const auto push = [&](float value, base::TimeTicks audible) {
    const std::vector<float> pcm(480, value);
    ASSERT_TRUE(sources.PushReference(reference, pcm, audible));
  };
  push(1, t0);
  push(2, t0 + ms(10));
  capture.Capture(t0 + ms(10));
  push(3, t0 + ms(5));  // Its block (t0 + 10 ms) went: late.
  push(4, t0 + ms(20));
  ASSERT_TRUE(sources.MarkReference(reference, false));
  push(5, t0 + ms(30));
  capture.Capture(t0 + ms(30));
  ASSERT_TRUE(sources.MarkReference(reference, true));
  push(6, t0 + ms(40));
  capture.Capture(t0 + ms(45));
  EXPECT_EQ((std::vector<std::string>{"discontinuity", "data", "data", "data",
                                      "discontinuity", "data", "restart",
                                      "data"}),
            log.events);
  EXPECT_EQ((std::vector<float>{1, 2, 4, 5, 6}), log.values);
  EXPECT_EQ((std::vector{ms(10), ms(0), ms(10), ms(0), ms(5)}), log.delays);
  ASSERT_TRUE(echo.aligner());
  EXPECT_EQ(1u, echo.aligner()->late());
}

// A reference set before the stream listens is the one it starts with.
TEST(NativeAudioSourcesTest, EchoReferenceSetBeforeListeningIsUsed) {
  NativeAudioSources sources;
  const auto endpoint = base::UnguessableToken::Create().ToString();
  const auto reference = base::UnguessableToken::Create().ToString();
  ASSERT_TRUE(sources.Register(endpoint, 1, kMinAudioCapacity));
  ASSERT_TRUE(sources.RegisterReference(reference, 1));
  ASSERT_TRUE(sources.SetInputReference(endpoint, reference));
  int native_starts = 0;
  EchoReferenceSwitch echo(
      sources.GetWeakPtr(), endpoint,
      {base::BindLambdaForTesting([&] { return ++native_starts > 0; }),
       base::DoNothing()});
  ASSERT_TRUE(echo.Start({}));
  EXPECT_EQ(0, native_starts);
  EXPECT_EQ(reference, echo.app_reference());
}

TEST(NativeAudioSourcesTest, RevokedChoiceIsRemovedWhenLastWatcherLeaves) {
  base::test::SingleThreadTaskEnvironment tasks;
  NativeAudioSources sources;
  const auto endpoint = base::UnguessableToken::Create().ToString();
  const auto reference = base::UnguessableToken::Create().ToString();
  ASSERT_TRUE(sources.Register(endpoint, 1, kMinAudioCapacity));
  ASSERT_TRUE(sources.RegisterReference(reference, 1));
  ASSERT_TRUE(sources.SetInputReference(endpoint, reference));
  {
    auto watch = sources.WatchInputReference(
        endpoint, base::BindRepeating([](const std::string&) {}));
    sources.Revoke(endpoint);
    EXPECT_EQ(1u, sources.ChoiceCountForTest());
  }
  tasks.RunUntilIdle();
  EXPECT_EQ(0u, sources.ChoiceCountForTest());
}

TEST(NativeAudioSourcesTest, ChoicesOutliveReentrantSubscriptionRemoval) {
  base::test::SingleThreadTaskEnvironment tasks;
  NativeAudioSources sources;
  const auto endpoint = base::UnguessableToken::Create().ToString();
  const auto reference = base::UnguessableToken::Create().ToString();
  ASSERT_TRUE(sources.Register(endpoint, 1, kMinAudioCapacity));
  ASSERT_TRUE(sources.RegisterReference(reference, 1));
  ASSERT_TRUE(sources.SetInputReference(endpoint, reference));
  auto capture = sources.WatchCapture(
      endpoint, base::BindRepeating([](base::TimeTicks) {}));
  base::CallbackListSubscription watch;
  watch = sources.WatchInputReference(
      endpoint, base::BindLambdaForTesting([&](const std::string& changed) {
        EXPECT_TRUE(changed.empty());
        watch = {};
        capture = {};
        EXPECT_EQ(1u, sources.ChoiceCountForTest());
      }));
  sources.Revoke(endpoint);
  sources.RevokeReference(reference);
  EXPECT_EQ(1u, sources.ChoiceCountForTest());

  watch = sources.WatchInputReference(
      endpoint, base::BindRepeating([](const std::string&) {}));
  tasks.RunUntilIdle();
  EXPECT_EQ(1u, sources.ChoiceCountForTest());
  watch = {};
  tasks.RunUntilIdle();
  EXPECT_EQ(0u, sources.ChoiceCountForTest());
}

}  // namespace
}  // namespace alloy::capture
