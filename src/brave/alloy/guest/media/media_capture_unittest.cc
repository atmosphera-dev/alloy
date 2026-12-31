// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// The app's end and the guest's end of a view's sound together: the real client
// and the real host, with a native capture that this test plays.
#include <dirent.h>
#include <fcntl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/run_loop.h"
#include "base/task/single_thread_task_runner.h"
#include "base/test/task_environment.h"
#include "brave/alloy/guest/media/media_client.h"
#include "brave/alloy/guest/media/media_host.h"
#include "brave/alloy/guest/media/reference_time_bridge.h"
#include "media/base/channel_layout.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::media {
namespace {
using namespace std::chrono_literals;
constexpr Owner kFirst{1, 2, 3, 4};
constexpr int kFrames = 48;
constexpr uint32_t kSlots = 4;
constexpr uint64_t kBudget = kSlots * kFrames * 2 * sizeof(float);

size_t Entries(const char* path) {
  size_t count = 0;
  DIR* directory = opendir(path);
  while (directory && readdir(directory)) ++count;
  if (directory) closedir(directory);
  return count;
}

// The slots of the guest's rings: each is one handle.
size_t Slots() {
  size_t count = 0;
  for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) {
    std::error_code gone;
    const auto target = std::filesystem::read_symlink(entry.path(), gone);
    count += target.string().find("alloy-pcm") != std::string::npos;
  }
  return count;
}

class Listener final : public AlloyGuestMediaHandler {
 public:
  void OnAudioPacket(CefRefPtr<AlloyGuestAudioPacket> packet) override {
    std::unique_lock lock(mutex);
    ++packets;
    if (told_stopped) ++after_stopped;
    if (last_time > packet->GetReferenceTimeUs() || last_sequence >= packet->GetSequence() ||
        last_generation > packet->GetGeneration()) ++backwards;
    last_time = packet->GetReferenceTimeUs();
    last_sequence = packet->GetSequence();
    last_generation = packet->GetGeneration();
    if (hold) held.push_back(packet);
    changed.notify_all();
    changed.wait(lock, [this] { return !busy; });
  }
  void OnClockSample(int64_t, uint64_t, uint64_t generation) override {
    std::lock_guard lock(mutex);
    if (generation) ++samples;
    changed.notify_all();
  }
  void OnStreamState(const CefString& state, uint64_t) override {
    std::lock_guard lock(mutex);
    states.push_back(state.ToString());
    told_stopped = states.back() == "stopped" && stopping;
    changed.notify_all();
  }
  void OnUnavailable() override { std::lock_guard lock(mutex); ++unavailable; }
  void OnClosed() override { std::lock_guard lock(mutex); ++closed; changed.notify_all(); }

  std::mutex mutex;
  std::condition_variable changed;
  int packets = 0, samples = 0, unavailable = 0, closed = 0;
  int after_stopped = 0, backwards = 0;
  uint64_t last_time = 0, last_sequence = 0, last_generation = 0;
  bool hold = false, busy = false, stopping = false, told_stopped = false;
  std::vector<std::string> states;
  std::vector<CefRefPtr<AlloyGuestAudioPacket>> held;

 private:
  IMPLEMENT_REFCOUNTING(Listener);
};

// A page that plays, as the browser of a view sees it: while it is audible, the
// host may have one native capture with a thread of its own.
class Guest {
 public:
  Guest() {
    host = std::make_unique<Host>(kFirst, clock,
        [this](Owner original, std::string operation, std::string payload) {
          if (sink) sink->Event(original, std::move(operation), std::move(payload));
        },
        [this](Envelope envelope, const std::vector<int>& handles) {
          stream::Resource resource{std::move(envelope), {}};
          for (int handle : handles)
            resource.handles.emplace_back(fcntl(handle, F_DUPFD_CLOEXEC, 0));
          if (sink) sink->Resource(std::move(resource));
          return true;
        },
        [this](bool reset) { Refresh(reset); });
    ExtensionEndpoint endpoint;
    endpoint.attach = [this](Feature, std::shared_ptr<ExtensionSink> attached) {
      sink = std::move(attached);
      sink->OwnerChanged(owner);
      return true;
    };
    endpoint.call = [this](Feature, std::string operation, std::string payload,
                           ExtensionCompletion completion) {
      Post([this, operation, payload, completion] {
        operations.push_back(operation);
        host->Call(owner, operation, payload, [this, completion](ProviderResult result, std::string value) {
          Post([this, completion, result, value] { completion(result, clock->Now(), value); });
        });
      });
      return true;
    };
    endpoint.release = [this](Feature, Owner original, std::string token) {
      Post([this, original, token] { host->Release(original, token, [](ProviderResult, std::string) {}); });
      return true;
    };
    client = MakeClient(std::move(endpoint));
  }
  ~Guest() {
    EndCapture();
    if (sink) { sink->Retire(); sink->Wait(); }
    host->Retire();
    tasks.RunUntilIdle();
  }
  void Play(bool audible) {
    audible_ = audible;
    if (audible) Refresh(false);
    else EndCapture();
  }
  void Navigate() {
    ++owner.document; ++owner.request;
    if (sink) sink->OwnerChanged(owner);
    host->OwnerChanged(owner, true);
  }
  bool capturing() const { return thread_.joinable(); }
  bool Start(CefRefPtr<Listener> listener, int frames = kFrames) {
    { std::lock_guard lock(listener->mutex); listener->stopping = listener->told_stopped = false; }
    return client->Start(listener, 48000, ::media::CHANNEL_LAYOUT_STEREO, frames, kSlots, kBudget);
  }
  bool Stop(CefRefPtr<Listener> listener) {
    { std::lock_guard lock(listener->mutex); listener->stopping = true; }
    return client->Stop();
  }
  // Runs the guest until the listener has seen it.
  bool Until(CefRefPtr<Listener> listener, std::function<bool()> seen) {
    const auto end = std::chrono::steady_clock::now() + 10s;
    while (std::chrono::steady_clock::now() < end) {
      tasks.RunUntilIdle();
      std::unique_lock lock(listener->mutex);
      if (listener->changed.wait_for(lock, 1ms, seen)) return true;
    }
    return false;
  }
  bool UntilStopped(CefRefPtr<Listener> listener) {
    return Until(listener, [&] { return listener->told_stopped; });
  }
  bool UntilPackets(CefRefPtr<Listener> listener, int more) {
    int target;
    { std::lock_guard lock(listener->mutex); target = listener->packets + more; }
    return Until(listener, [&] { return listener->packets >= target; });
  }

  base::test::TaskEnvironment tasks;
  Owner owner = kFirst;
  const std::shared_ptr<const SessionClock> clock = std::make_shared<const SessionClock>();
  std::unique_ptr<Host> host;
  std::shared_ptr<ExtensionSink> sink;
  CefRefPtr<AlloyGuestMedia> client;
  std::vector<std::string> operations;

 private:
  void Post(std::function<void()> task) {
    runner_->PostTask(FROM_HERE, base::BindOnce([](std::function<void()> task) { task(); },
                                                std::move(task)));
  }
  void Refresh(bool reset) {
    if (reset) EndCapture();
    CefAudioParameters params;
    if (!audible_ || capturing() || !host->Parameters(params)) return;
    host->Started(params, 2);
    end_ = false;
    thread_ = std::thread([this, frames = params.frames_per_buffer] {
      const std::vector<float> samples(frames, 0.5f);
      const float* channels[] = {samples.data(), samples.data()};
      while (!end_) {
        const auto now = base::TimeTicks::Now();
        ScopedSourceReference reference(ScopedSourceReference::Kind::kAudio,
                                        {now, now.since_origin().InMicroseconds(), 0});
        host->Packet(channels, frames);
        std::this_thread::sleep_for(100us);
      }
    });
  }
  void EndCapture() {
    if (!capturing()) return;
    end_ = true;
    thread_.join();
    host->Stopped();
  }
  const scoped_refptr<base::SingleThreadTaskRunner> runner_ =
      base::SingleThreadTaskRunner::GetCurrentDefault();
  bool audible_ = false;
  std::atomic<bool> end_{false};
  std::thread thread_;
};

TEST(GuestMediaCapture, StopEndsTheNativeCaptureAndAStartGoesOnLater) {
  Guest guest;
  CefRefPtr<Listener> listener = new Listener;
  guest.Play(true);
  ASSERT_TRUE(guest.Start(listener));
  ASSERT_TRUE(guest.UntilPackets(listener, 5));
  EXPECT_FALSE(guest.Start(listener)) << "one capture at a time";
  const uint64_t generation = listener->last_generation;
  ASSERT_TRUE(guest.Stop(listener));
  ASSERT_TRUE(guest.UntilStopped(listener));
  EXPECT_FALSE(guest.capturing());
  const int packets = listener->packets;
  guest.tasks.RunUntilIdle();
  std::this_thread::sleep_for(20ms);
  guest.tasks.RunUntilIdle();
  EXPECT_EQ(packets, listener->packets);
  ASSERT_TRUE(guest.Start(listener, kFrames / 2));
  ASSERT_TRUE(guest.UntilPackets(listener, 5));
  EXPECT_GT(listener->last_generation, generation);
  EXPECT_EQ(0, listener->backwards);
  EXPECT_EQ(0, listener->after_stopped);
  EXPECT_EQ(0, listener->unavailable);
}
// Packets and states can wait behind a handler that takes its time.
TEST(GuestMediaCapture, WhatWaitedAtTheStopDoesNotCome) {
  Guest guest;
  CefRefPtr<Listener> listener = new Listener;
  listener->busy = true;
  // Also when the test ends early: the guest waits for this handler.
  base::ScopedClosureRunner ready(base::BindOnce([](Listener* listener) {
    { std::lock_guard lock(listener->mutex); listener->busy = false; }
    listener->changed.notify_all();
  }, base::Unretained(listener.get())));
  guest.Play(true);
  ASSERT_TRUE(guest.Start(listener));
  ASSERT_TRUE(guest.UntilPackets(listener, 1));
  // The others have all slots by now, or will never get them.
  for (int i = 0; i < 20; ++i) {
    std::this_thread::sleep_for(1ms);
    guest.tasks.RunUntilIdle();
  }
  guest.Play(false);  // Its own "stopped" waits as well, and is for nobody after ours.
  guest.tasks.RunUntilIdle();
  ASSERT_TRUE(guest.Stop(listener));
  ready.RunAndReset();
  ASSERT_TRUE(guest.UntilStopped(listener));
  EXPECT_EQ(1, listener->packets);
  EXPECT_EQ(1, std::ranges::count(listener->states, "stopped"));
}
TEST(GuestMediaCapture, StopWithoutACaptureDoesNothing) {
  Guest guest;
  CefRefPtr<Listener> listener = new Listener;
  EXPECT_FALSE(guest.Stop(listener));
  guest.Play(true);
  ASSERT_TRUE(guest.Start(listener));
  EXPECT_TRUE(guest.Stop(listener));  // The guest has not heard of the start yet.
  EXPECT_FALSE(guest.Stop(listener));
  ASSERT_TRUE(guest.UntilStopped(listener));
  EXPECT_FALSE(guest.capturing());
  EXPECT_EQ(0, listener->packets);
  EXPECT_EQ(std::vector<std::string>{"stopped"}, listener->states);
  guest.sink->Retire();
  guest.sink->Wait();
  EXPECT_FALSE(guest.Stop(listener));
  EXPECT_FALSE(guest.Start(listener));
  EXPECT_EQ(1, listener->closed);
}
TEST(GuestMediaCapture, OnlyTheLastOfManyCommandsCounts) {
  Guest guest;
  CefRefPtr<Listener> listener = new Listener;
  guest.Play(true);
  for (int i = 0; i < 20; ++i) {
    ASSERT_TRUE(guest.Start(listener));
    ASSERT_TRUE(guest.Stop(listener));
  }
  ASSERT_TRUE(guest.Start(listener));
  ASSERT_TRUE(guest.UntilPackets(listener, 3));
  EXPECT_TRUE(guest.capturing());
  EXPECT_EQ(0, listener->unavailable);
}
TEST(GuestMediaCapture, StartsAndStopsLeaveNothingBehind) {
  Guest guest;
  CefRefPtr<Listener> listener = new Listener;
  size_t files = 0, threads = 0;
  for (int round = 0; round < 200; ++round) {
    // The page begins and ends to play at every point of the way.
    guest.Play(round % 3);
    ASSERT_TRUE(guest.Start(listener));
    if (round % 2) guest.tasks.RunUntilIdle();
    guest.Play(round % 5);
    if (round % 5 && round % 4 == 0) ASSERT_TRUE(guest.UntilPackets(listener, 1));
    if (round % 7 == 0) guest.Navigate();
    ASSERT_TRUE(guest.Stop(listener));
    if (round % 2) guest.Play(round % 4);
    ASSERT_TRUE(guest.UntilStopped(listener));
    EXPECT_FALSE(guest.capturing());
    guest.tasks.RunUntilIdle();
    if (round == 9) { files = Entries("/proc/self/fd"); threads = Entries("/proc/self/task"); }
  }
  EXPECT_EQ(0, listener->after_stopped);
  EXPECT_EQ(0, listener->backwards);
  EXPECT_EQ(0, listener->unavailable);
  EXPECT_TRUE(guest.Until(listener, [&] { return Entries("/proc/self/fd") == files; }));
  EXPECT_EQ(threads, Entries("/proc/self/task"));
}
TEST(GuestMediaCapture, HeldPacketsOutliveTheirCaptureAndThenLetItsMemoryGo) {
  Guest guest;
  CefRefPtr<Listener> listener = new Listener;
  guest.Play(true);
  listener->hold = true;
  ASSERT_TRUE(guest.Start(listener));
  ASSERT_TRUE(guest.Until(listener, [&] { return listener->held.size() == kSlots; }));
  ASSERT_TRUE(guest.Stop(listener));
  ASSERT_TRUE(guest.UntilStopped(listener));
  listener->hold = false;
  // The new capture has all of its slots, whatever the app still holds.
  ASSERT_TRUE(guest.Start(listener));
  ASSERT_TRUE(guest.UntilPackets(listener, 2 * kSlots));
  float sample = 0;
  EXPECT_EQ(sizeof(sample), listener->held.front()->ReadSamples(&sample, sizeof(sample), 0));
  EXPECT_EQ(0.5f, sample);
  ASSERT_TRUE(guest.Stop(listener));
  ASSERT_TRUE(guest.UntilStopped(listener));
  EXPECT_TRUE(guest.Until(listener, [&] { return Slots() == kSlots; }));
  listener->held.clear();
  EXPECT_TRUE(guest.Until(listener, [&] { return !Slots(); }));
}
TEST(GuestMediaCapture, TheClockNeedsAHandlerButNoCapture) {
  Guest guest;
  CefRefPtr<Listener> listener = new Listener;
  guest.Play(true);
  EXPECT_FALSE(guest.client->SynchronizeClock());
  ASSERT_TRUE(guest.client->Attach(listener));
  ASSERT_TRUE(guest.client->SynchronizeClock());
  ASSERT_TRUE(guest.Until(listener, [&] { return listener->samples == 1; }));
  EXPECT_EQ(std::vector<std::string>{"clock"}, guest.operations);
  EXPECT_FALSE(guest.capturing());
  ASSERT_TRUE(guest.Start(listener));
  ASSERT_TRUE(guest.UntilPackets(listener, 1));
  ASSERT_TRUE(guest.Stop(listener));
  ASSERT_TRUE(guest.UntilStopped(listener));
  ASSERT_TRUE(guest.client->SynchronizeClock());
  ASSERT_TRUE(guest.Until(listener, [&] { return listener->samples == 2; }));
  EXPECT_FALSE(guest.capturing());
}
TEST(GuestMediaCapture, TheLatestHandlerHearsEverythingFromThenOn) {
  Guest guest;
  CefRefPtr<Listener> first = new Listener, second = new Listener;
  guest.Play(true);
  ASSERT_TRUE(guest.client->Attach(first));
  ASSERT_TRUE(guest.Start(second));
  ASSERT_TRUE(guest.UntilPackets(second, 2));
  EXPECT_TRUE(first->states.empty());
  EXPECT_EQ(0, first->packets);
  ASSERT_TRUE(guest.Stop(second));
  guest.sink->Retire();
  guest.sink->Wait();
  EXPECT_EQ(0, first->closed);
  EXPECT_EQ(1, second->closed);
}
TEST(GuestMediaCapture, AReplacedHandlerDoesNotHearWhatWaited) {
  Guest guest;
  CefRefPtr<Listener> first = new Listener, second = new Listener;
  first->busy = true;
  base::ScopedClosureRunner ready(base::BindOnce([](Listener* listener) {
    { std::lock_guard lock(listener->mutex); listener->busy = false; }
    listener->changed.notify_all();
  }, base::Unretained(first.get())));
  guest.Play(true);
  ASSERT_TRUE(guest.Start(first));
  ASSERT_TRUE(guest.UntilPackets(first, 1));
  ASSERT_TRUE(guest.client->SynchronizeClock());
  for (int i = 0; i < 20; ++i) guest.tasks.RunUntilIdle();
  ASSERT_TRUE(guest.client->Attach(second));
  ready.RunAndReset();
  ASSERT_TRUE(guest.UntilPackets(second, 5));
  EXPECT_EQ(1, second->samples);
  EXPECT_EQ(0, first->samples);
  EXPECT_EQ(1, first->packets);
}
// The guest refuses a rate of 1. Its answer waits behind the handler until the
// capture that it is about has been replaced.
TEST(GuestMediaCapture, AFaultIsToldOnlyForTheCaptureOfNow) {
  for (bool fault : {false, true}) {
    SCOPED_TRACE(fault);
    Guest guest;
    CefRefPtr<Listener> listener = new Listener;
    listener->busy = true;
    base::ScopedClosureRunner ready(base::BindOnce([](Listener* listener) {
      { std::lock_guard lock(listener->mutex); listener->busy = false; }
      listener->changed.notify_all();
    }, base::Unretained(listener.get())));
    auto refused = [&] {
      EXPECT_TRUE(guest.client->Start(listener, 1, ::media::CHANNEL_LAYOUT_STEREO, kFrames, kSlots,
                                      kBudget));
      guest.tasks.RunUntilIdle();
    };
    guest.Play(true);
    ASSERT_TRUE(guest.Start(listener));
    ASSERT_TRUE(guest.UntilPackets(listener, 1));
    ASSERT_TRUE(guest.client->Stop());
    refused();
    ASSERT_TRUE(guest.client->Stop());
    if (fault) refused();
    else ASSERT_TRUE(guest.Start(listener));
    ready.RunAndReset();
    if (fault) {
      EXPECT_TRUE(guest.Until(listener, [&] { return listener->unavailable > 0; }));
    } else {
      EXPECT_TRUE(guest.UntilPackets(listener, 3));
    }
    std::lock_guard lock(listener->mutex);
    EXPECT_EQ(fault ? 1 : 0, listener->unavailable);
  }
}
TEST(GuestMediaCapture, AnotherThreadCanChangeThePacketSizeAtAnyMoment) {
  Guest guest;
  CefRefPtr<Listener> listener = new Listener;
  guest.Play(true);
  ASSERT_TRUE(guest.client->Attach(listener));
  std::atomic<bool> over{false};
  std::thread app([&] {
    for (int i = 0; i < 1000; ++i) {
      EXPECT_TRUE(guest.client->Start(listener, 48000, ::media::CHANNEL_LAYOUT_STEREO,
                                      i % 2 ? kFrames : kFrames / 2, kSlots, kBudget));
      std::this_thread::sleep_for(std::chrono::microseconds(i % 700));
      EXPECT_TRUE(guest.client->Stop());
    }
    over = true;
  });
  while (!over) guest.tasks.RunUntilIdle();
  app.join();
  std::lock_guard lock(listener->mutex);
  EXPECT_GT(listener->packets, 0);
  EXPECT_EQ(0, listener->unavailable);
}
}  // namespace
}  // namespace alloy::guest::media
