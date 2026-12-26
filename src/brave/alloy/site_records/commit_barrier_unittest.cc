// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/site_records/commit_barrier.h"

#include <algorithm>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::site_records {
namespace {

class CommitBarrierTest : public testing::Test {
 protected:
  // Joins the line for sure before it returns; the caller holds the barrier.
  void Queue(char name, bool urgent) {
    const auto before = barrier_.waiting();
    threads_.emplace_back([this, name, urgent] {
      if (urgent) {
        std::lock_guard lock(barrier_.urgent());
        order_ += name;
      } else {
        std::lock_guard lock(barrier_);
        order_ += name;
      }
    });
    while (barrier_.waiting() == before) {
      std::this_thread::yield();
    }
  }
  void Join() {
    for (auto& thread : threads_) {
      thread.join();
    }
    threads_.clear();
  }

  CommitBarrier barrier_;
  std::string order_;  // Behind the barrier.
  std::vector<std::thread> threads_;
};

TEST_F(CommitBarrierTest, AdmitsInTheOrderOfArrival) {
  {
    std::unique_lock lock(barrier_);
    for (char name : std::string("abcdefgh")) {
      Queue(name, false);
    }
  }
  Join();
  EXPECT_EQ("abcdefgh", order_);
  EXPECT_EQ(9u, barrier_.completed());
}

TEST_F(CommitBarrierTest, UrgentCallersGoFirstInTheirOwnOrder) {
  {
    std::lock_guard lock(barrier_);
    Queue('a', false);
    Queue('b', false);
    Queue('X', true);
    Queue('c', false);
    Queue('Y', true);
  }
  Join();
  EXPECT_EQ("XYabc", order_);
}

TEST_F(CommitBarrierTest, WhoLeavesCannotComeBackBeforeThoseWhoWait) {
  std::unique_lock lock(barrier_);
  Queue('a', false);
  lock.unlock();
  lock.lock();
  EXPECT_EQ("a", order_);
  Queue('b', false);
  lock.unlock();
  Join();
  EXPECT_EQ("ab", order_);
}

TEST_F(CommitBarrierTest, OthersGetInBetweenTwoUrgentCallsOfOneThread) {
  std::unique_lock lock(barrier_.urgent());
  for (char name : std::string("abc")) {
    Queue(name, false);
    lock.unlock();
    lock.lock();
    EXPECT_EQ(name, order_.back());
    order_ += '!';
  }
  lock.unlock();
  Join();
  EXPECT_EQ("a!b!c!", order_);
}

TEST_F(CommitBarrierTest, CompletedCountsOnlyThoseWhoLeft) {
  EXPECT_EQ(0u, barrier_.completed());
  std::unique_lock lock(barrier_);
  EXPECT_EQ(0u, barrier_.completed());
  lock.unlock();
  EXPECT_EQ(1u, barrier_.completed());
}

TEST_F(CommitBarrierTest, NoWakeUpIsLostAndNobodyIsInsideTwice) {
  constexpr int kThreads = 12;
  constexpr int kRounds = 2000;
  int inside = 0;
  int total = 0;
  uint64_t most_overtaken = 0;
  for (int i = 0; i < kThreads; ++i) {
    threads_.emplace_back([&, urgent = i == 0] {
      for (int round = 0; round < kRounds; ++round) {
        const auto work = [&] {
          EXPECT_EQ(1, ++inside);
          ++total;
          if (!urgent) {
            most_overtaken = std::max(most_overtaken, barrier_.overtaken());
          } else {
            EXPECT_EQ(0u, barrier_.overtaken());
          }
          --inside;
        };
        if (urgent) {
          std::lock_guard lock(barrier_.urgent());
          work();
        } else {
          std::lock_guard lock(barrier_);
          work();
        }
      }
    });
  }
  Join();
  EXPECT_EQ(kThreads * kRounds, total);
  EXPECT_EQ(static_cast<uint64_t>(kThreads * kRounds), barrier_.completed());
  // Everyone else once, and the urgent one again after each of them.
  EXPECT_LE(most_overtaken, 2u * kThreads);
}

}  // namespace
}  // namespace alloy::site_records
