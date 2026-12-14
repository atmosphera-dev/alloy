// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/display_device_feed.h"

#include <string>
#include <vector>

#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/memory/weak_ptr.h"
#include "base/run_loop.h"
#include "base/task/sequenced_task_runner.h"
#include "base/test/task_environment.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

class RecordingDevice final : public DisplayDeviceFeed::Device {
 public:
  void OnMuted(bool muted) override {
    events.push_back(muted ? "muted" : "unmuted");
  }
  void OnEnded() override { events.push_back("ended"); }
  void OnFrame(const std::string& label) { events.push_back("frame:" + label); }

  base::WeakPtr<Device> GetWeakPtr() { return weak_factory_.GetWeakPtr(); }

  std::vector<std::string> events;

 private:
  base::WeakPtrFactory<RecordingDevice> weak_factory_{this};
};

TEST(DisplayDeviceFeedTest, EndBeforeAttachRejectsAttach) {
  base::test::TaskEnvironment env;
  auto feed = base::MakeRefCounted<DisplayDeviceFeed>(
      base::SequencedTaskRunner::GetCurrentDefault(), base::DoNothing());
  feed->End();

  RecordingDevice device;
  bool initial_muted = true;
  EXPECT_FALSE(feed->Attach(device.GetWeakPtr(), &initial_muted));
  EXPECT_FALSE(feed->Post(base::BindOnce(
      [](DisplayDeviceFeed::Device&) { ADD_FAILURE() << "should not run"; })));
  env.RunUntilIdle();
  EXPECT_TRUE(device.events.empty());
}

TEST(DisplayDeviceFeedTest, PreAttachSetMutedReplaysOnAttachBeforeFirstFrame) {
  base::test::TaskEnvironment env;
  auto feed = base::MakeRefCounted<DisplayDeviceFeed>(
      base::SequencedTaskRunner::GetCurrentDefault(), base::DoNothing());
  feed->SetMuted(true);

  RecordingDevice device;
  bool initial_muted = false;
  ASSERT_TRUE(feed->Attach(device.GetWeakPtr(), &initial_muted));
  EXPECT_TRUE(initial_muted);
  if (initial_muted) {
    device.OnMuted(true);
  }
  EXPECT_TRUE(feed->Post(base::BindOnce([](DisplayDeviceFeed::Device& d) {
    static_cast<RecordingDevice&>(d).OnFrame("1");
  })));
  feed->SetMuted(false);
  EXPECT_TRUE(feed->Post(base::BindOnce([](DisplayDeviceFeed::Device& d) {
    static_cast<RecordingDevice&>(d).OnFrame("2");
  })));
  feed->End();
  env.RunUntilIdle();

  EXPECT_EQ(device.events, (std::vector<std::string>{"muted", "frame:1",
                                                     "unmuted", "frame:2",
                                                     "ended"}));
}

TEST(DisplayDeviceFeedTest, PreAttachMuteThenUnmuteClearsInitialMute) {
  base::test::TaskEnvironment env;
  auto feed = base::MakeRefCounted<DisplayDeviceFeed>(
      base::SequencedTaskRunner::GetCurrentDefault(), base::DoNothing());
  feed->SetMuted(true);
  feed->SetMuted(false);

  RecordingDevice device;
  bool initial_muted = true;
  ASSERT_TRUE(feed->Attach(device.GetWeakPtr(), &initial_muted));
  EXPECT_FALSE(initial_muted);
  feed->End();
  feed->End();
  env.RunUntilIdle();
  EXPECT_EQ(device.events, (std::vector<std::string>{"ended"}));
}

}  // namespace
}  // namespace alloy::capture
