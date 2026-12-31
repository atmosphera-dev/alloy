// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/session/host_turns.h"

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "base/functional/bind.h"
#include "base/task/single_thread_task_runner.h"
#include "base/test/task_environment.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest {
namespace {
using namespace std::chrono_literals;
constexpr auto kStuck = 10s;  // Only for a host that never wakes.
constexpr auto kDue = base::Seconds(2);  // Long enough to see the host asleep before.

SessionId Id() {
  SessionId id = {};
  id[0] = 1;
  return id;
}

// The real loop, pump and socket, with steps that a test gives. Another thread
// plays the app and the native world, and looks from outside whether the host sleeps.
class Host {
 public:
  Host() : tid_(static_cast<pid_t>(syscall(SYS_gettid))) {
    EXPECT_EQ(0, socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds_));
    EXPECT_EQ(0, fcntl(fds_[0], F_SETFL, O_NONBLOCK));
    work.before = [] { return false; };
    work.after = [] { return false; };
    work.closing = [this] { return closing; };
    work.finished = [this] { return done.load(); };
    work.send = [this] {
      if (peer_.Send(fds_[0], queue.front())) queue.pop_front();
    };
    work.receive = [this] {
      Envelope message;
      if (!peer_.Receive(fds_[0], &message)) return;
      happened.push_back("received " + message.payload);
      if (message.message == Message::kClose) done = true;
    };
    work.lost = [this] { happened.push_back("lost"); done = true; };
  }
  ~Host() { CloseApp(); close(fds_[0]); }

  // Runs the host until it is done. False when it slept on although |outside|
  // had given it a reason to wake; then it is woken by force.
  bool Run(std::function<void()> outside) {
    auto after = work.after;
    work.after = [this, after] { ++turns_; return after(); };
    std::thread world(outside);
    std::mutex mutex;
    std::condition_variable changed;
    bool ended = false, stuck = false;
    std::thread guard([&] {
      std::unique_lock lock(mutex);
      stuck = !changed.wait_for(lock, kStuck, [&] { return ended; });
      if (!stuck) return;
      done = true;
      Post([] {});
      shutdown(fds_[1], SHUT_RDWR);
    });
    RunHostTurns(fds_[0], queue, work);
    { std::lock_guard lock(mutex); ended = true; }
    changed.notify_all();
    guard.join();
    world.join();
    return !stuck;
  }

  // From outside: waits until the host sleeps and takes no turn any more. One that
  // is done is only waited for, and that is no sleep.
  bool Sleeps() {
    const auto end = std::chrono::steady_clock::now() + kStuck / 2;
    while (!done && std::chrono::steady_clock::now() < end) {
      const int before = turns_;
      bool asleep = true;
      for (int look = 0; asleep && look < 50; ++look) {
        std::this_thread::sleep_for(1ms);
        asleep = ThreadState() == 'S' && turns_ == before && !done;
      }
      if (asleep) return true;
    }
    return false;
  }
  void Post(std::function<void()> task) {
    runner_->PostTask(FROM_HERE, base::BindOnce([](std::function<void()> task) { task(); },
                                                std::move(task)));
  }
  void Send(Message message, std::string payload = {}) {
    std::lock_guard lock(app_mutex_);
    EXPECT_TRUE(app_.Send(fds_[1], {message, {}, 0, {}, std::move(payload)}));
  }
  std::string Read() {
    Envelope message;
    EXPECT_TRUE(app_.Receive(fds_[1], &message));
    return message.payload;
  }
  void CloseApp() { if (fds_[1] >= 0) close(std::exchange(fds_[1], -1)); }

  base::test::TaskEnvironment tasks{base::test::TaskEnvironment::MainThreadType::UI};
  ControlQueue queue;
  HostWork work;
  bool closing = false;
  std::atomic<bool> done{false};
  std::vector<std::string> happened;  // On the host's thread.
  int fds_[2] = {-1, -1};

 private:
  char ThreadState() const {
    std::ifstream file("/proc/self/task/" + std::to_string(tid_) + "/stat");
    std::string text((std::istreambuf_iterator<char>(file)), {});
    const auto name = text.rfind(')');
    return name == std::string::npos || name + 2 >= text.size() ? '?' : text[name + 2];
  }
  const pid_t tid_;
  const scoped_refptr<base::SingleThreadTaskRunner> runner_ =
      base::SingleThreadTaskRunner::GetCurrentDefault();
  std::atomic<int> turns_{0};
  std::mutex app_mutex_;
  Peer peer_{Id()}, app_{Id()};
};

TEST(GuestHostTurns, SleepsUntilAnotherThreadPostsATask) {
  Host host;
  EXPECT_TRUE(host.Run([&] {
    EXPECT_TRUE(host.Sleeps());
    host.Post([&] { host.done = true; });
  }));
}
TEST(GuestHostTurns, SleepsUntilADelayedTaskIsDue) {
  Host host;
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostDelayedTask(
      FROM_HERE, base::BindOnce([](Host* host) { host->done = true; }, base::Unretained(&host)), kDue);
  EXPECT_TRUE(host.Run([&] { EXPECT_TRUE(host.Sleeps()); }));
}
TEST(GuestHostTurns, SleepsUntilControlInputAndReadsAllOfIt) {
  Host host;
  EXPECT_TRUE(host.Run([&] {
    EXPECT_TRUE(host.Sleeps());
    host.Send(Message::kNavigate, "1");
    host.Send(Message::kNavigate, "2");
    EXPECT_TRUE(host.Sleeps());
    host.Send(Message::kClose, "3");
  }));
  EXPECT_EQ((std::vector<std::string>{"received 1", "received 2", "received 3"}), host.happened);
}
TEST(GuestHostTurns, SleepsUntilTheAppIsGone) {
  Host host;
  EXPECT_TRUE(host.Run([&] {
    EXPECT_TRUE(host.Sleeps());
    host.CloseApp();
  }));
  EXPECT_EQ(std::vector<std::string>{"lost"}, host.happened);
}
// A host that closes does not read, but it still hears that the app is gone, once.
// Neither unread input nor the dead connection keeps it awake.
TEST(GuestHostTurns, AClosingHostSleepsBesideUnreadInputAndALostApp) {
  Host host;
  host.closing = true;
  host.work.lost = [&] { host.happened.push_back("lost"); };
  EXPECT_TRUE(host.Run([&] {
    EXPECT_TRUE(host.Sleeps());
    host.Send(Message::kNavigate, "unread");
    EXPECT_TRUE(host.Sleeps());
    host.CloseApp();
    EXPECT_TRUE(host.Sleeps());
    host.Post([&] { host.queue.Push({Message::kViewClosed, {}, 0, {}, {}}); });
    EXPECT_TRUE(host.Sleeps());
    host.Post([&] { host.done = host.queue.empty(); });
  }));
  EXPECT_EQ(std::vector<std::string>{"lost"}, host.happened);
}
TEST(GuestHostTurns, SleepsUntilTheTimeThatAStepWaitsFor) {
  Host host;
  HostAlarm alarm;
  const auto when = base::TimeTicks::Now() + kDue;
  host.work.before = [&] {
    const auto now = base::TimeTicks::Now();
    alarm.Set(when, now);
    if (now < when) return false;
    return !host.done.exchange(true);
  };
  EXPECT_TRUE(host.Run([&] { EXPECT_TRUE(host.Sleeps()); }));
}
TEST(GuestHostTurns, AnAlarmThatIsTakenBackOrHasComeDoesNotWake) {
  Host host;
  HostAlarm alarm;
  const auto start = base::TimeTicks::Now();
  alarm.Set(start + base::Milliseconds(100), start);
  alarm.Set({}, start);
  host.work.before = [&] { alarm.Set(start, base::TimeTicks::Now()); return false; };
  std::atomic<int> turns{0};
  host.work.after = [&] { ++turns; return false; };
  EXPECT_TRUE(host.Run([&] {
    EXPECT_TRUE(host.Sleeps());
    const int before = turns;
    std::this_thread::sleep_for(200ms);
    EXPECT_EQ(before, turns);
    host.Post([&] { host.done = true; });
  }));
}
// Steps wait for each other, and one can have more to do than fits into a turn.
TEST(GuestHostTurns, AHostWhoseStepsHaveMoreToDoDoesNotSleep) {
  for (bool ahead : {false, true}) {
    SCOPED_TRACE(ahead);
    Host host;
    int steps = 0;
    (ahead ? host.work.before : host.work.after) = [&] {
      if (++steps == 5) host.done = true;
      return true;
    };
    EXPECT_TRUE(host.Run([] {}));
    EXPECT_EQ(5, steps);
  }
}
TEST(GuestHostTurns, WhatAMessageAsksForIsDoneBeforeSleeping) {
  for (bool ahead : {false, true}) for (bool asleep : {false, true}) {
    SCOPED_TRACE(ahead);
    SCOPED_TRACE(asleep);
    Host host;
    bool asked = false;
    auto receive = host.work.receive;
    host.work.receive = [&] { receive(); asked = true; };
    (ahead ? host.work.before : host.work.after) = [&] {
      return asked && !host.done.exchange(true);
    };
    if (!asleep) host.Send(Message::kNavigate, "1");
    EXPECT_TRUE(host.Run([&] {
      if (!asleep) return;
      EXPECT_TRUE(host.Sleeps());
      host.Send(Message::kNavigate, "1");
    }));
  }
}
TEST(GuestHostTurns, TheFirstOutputEndsTheBatchThatEndedTheSleep) {
  Host host;
  auto send = host.work.send;
  host.work.send = [&] { host.happened.push_back("sent"); send(); };
  EXPECT_TRUE(host.Run([&] {
    EXPECT_TRUE(host.Sleeps());
    host.Post([&] {
      host.happened.push_back("first");
      host.Post([&] { host.happened.push_back("second"); host.done = true; });
      host.queue.Push({Message::kActive, {}, 0, {}, {}});
    });
  }));
  EXPECT_EQ((std::vector<std::string>{"first", "sent", "second"}), host.happened);
}
TEST(GuestHostTurns, ControlDoesNotCutABatchShort) {
  Host host;
  // Each task posts the next, so the pump looks at its handles in between.
  std::function<void(int)> chain = [&](int left) {
    if (left == 5) host.Send(Message::kClose, "control");
    host.happened.push_back(std::to_string(left));
    if (left > 1) host.Post([&, left] { chain(left - 1); });
  };
  EXPECT_TRUE(host.Run([&] {
    EXPECT_TRUE(host.Sleeps());
    host.Post([&] { chain(5); });
  }));
  EXPECT_EQ((std::vector<std::string>{"5", "4", "3", "2", "1", "received control"}), host.happened);
}
TEST(GuestHostTurns, ASlowAppStopsNativeWorkWithoutKeepingTheHostAwake) {
  Host host;
  const std::string large(1 << 20, 'x');
  bool sent = false;
  auto send = host.work.send;
  host.work.send = [&] { send(); sent = host.queue.empty(); };
  EXPECT_TRUE(host.Run([&] {
    EXPECT_TRUE(host.Sleeps());
    host.Post([&] { host.queue.Push({Message::kTitle, {}, 0, {1, 1, 1, 1}, large}); });
    EXPECT_TRUE(host.Sleeps());
    host.Post([&] { host.happened.push_back(sent ? "after" : "before"); host.done = true; });
    EXPECT_TRUE(host.Sleeps());
    EXPECT_EQ(large, host.Read());
  }));
  EXPECT_EQ(std::vector<std::string>{"after"}, host.happened);
}
// The dangerous moment is the one between the last look and the sleep.
TEST(GuestHostTurns, NothingIsLostOnTheWayIntoTheSleep) {
  Host host;
  constexpr int kRounds = 3000;
  std::atomic<int> tasks{0}, messages{0};
  auto receive = host.work.receive;
  host.work.receive = [&] { ++messages; receive(); };
  EXPECT_TRUE(host.Run([&] {
    for (int round = 0; round < kRounds; ++round) {
      const bool task = round % 2;
      auto& seen = task ? tasks : messages;
      const int before = seen;
      if (task) host.Post([&] { ++tasks; });
      else host.Send(Message::kNavigate);
      const auto end = std::chrono::steady_clock::now() + kStuck;
      while (seen == before && !host.done && std::chrono::steady_clock::now() < end) {}
      // Meets the host at another point of its way each time.
      const auto pause = std::chrono::steady_clock::now() + std::chrono::nanoseconds(round * 50);
      while (std::chrono::steady_clock::now() < pause) {}
    }
    host.Post([&] { host.done = true; });
  }));
  EXPECT_EQ(kRounds / 2, tasks);
  EXPECT_EQ(kRounds / 2, messages);
}
}  // namespace
}  // namespace alloy::guest
