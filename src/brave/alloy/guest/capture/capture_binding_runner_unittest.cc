// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/capture_binding_runner.h"

#include <mutex>
#include <vector>

#include "base/synchronization/waitable_event.h"
#include "base/test/bind.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

// Tasks run in posting order on the runner's own thread, which is the
// runner's current default; other threads aren't its sequence.
TEST(CaptureBindingRunnerTest, RunsTasksInOrderOnItsOwnThread) {
  auto runner = CaptureBindingRunner::Start("capture-test");
  EXPECT_FALSE(runner->RunsTasksInCurrentSequence());
  std::vector<int> order;
  bool on_runner = false;
  bool current = false;
  for (int i = 0; i < 5; ++i) {
    ASSERT_TRUE(runner->PostTask(FROM_HERE, base::BindLambdaForTesting([&, i] {
      order.push_back(i);
    })));
  }
  ASSERT_TRUE(runner->PostTask(FROM_HERE, base::BindLambdaForTesting([&] {
    on_runner = runner->RunsTasksInCurrentSequence();
    current = base::SingleThreadTaskRunner::GetCurrentDefault() == runner;
  })));
  runner->Quit();
  runner->WaitUntilExited();
  EXPECT_EQ((std::vector{0, 1, 2, 3, 4}), order);
  EXPECT_TRUE(on_runner);
  EXPECT_TRUE(current);
}

// A delayed task runs after an immediate task posted after it.
TEST(CaptureBindingRunnerTest, DelayedTasksRunOnceDue) {
  auto runner = CaptureBindingRunner::Start("capture-test");
  std::vector<int> order;
  base::WaitableEvent done;
  runner->PostDelayedTask(FROM_HERE, base::BindLambdaForTesting([&] {
                            order.push_back(2);
                            done.Signal();
                          }),
                          base::Milliseconds(20));
  runner->PostTask(FROM_HERE, base::BindLambdaForTesting([&] {
    order.push_back(1);
  }));
  done.Wait();
  runner->Quit();
  runner->WaitUntilExited();
  EXPECT_EQ((std::vector{1, 2}), order);
}

// Quit from the runner's own task: the tasks already posted still run, later
// posts are refused, and the thread exits by itself.
TEST(CaptureBindingRunnerTest, QuitFromItsOwnTaskDrainsThenExits) {
  auto runner = CaptureBindingRunner::Start("capture-test");
  std::vector<int> order;
  base::WaitableEvent posted;
  runner->PostTask(FROM_HERE, base::BindLambdaForTesting([&] {
    posted.Wait();
    order.push_back(1);
    runner->Quit();
  }));
  runner->PostTask(FROM_HERE, base::BindLambdaForTesting([&] {
    order.push_back(2);
  }));
  posted.Signal();
  runner->WaitUntilExited();
  EXPECT_FALSE(runner->PostTask(FROM_HERE, base::BindLambdaForTesting([&] {
    order.push_back(3);
  })));
  EXPECT_EQ((std::vector{1, 2}), order);
}

}  // namespace
}  // namespace alloy::capture
