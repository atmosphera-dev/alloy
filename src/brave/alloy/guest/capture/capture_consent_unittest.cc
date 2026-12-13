// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <optional>

#include "base/synchronization/waitable_event.h"
#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "base/threading/thread.h"
#include "brave/alloy/guest/capture/device_consent.h"
#include "brave/alloy/guest/capture/display_broker.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

// Runs |task| on a separate thread and waits for it.
void OnOtherThread(base::OnceClosure task) {
  base::Thread thread("app");
  ASSERT_TRUE(thread.Start());
  base::WaitableEvent done;
  thread.task_runner()->PostTask(FROM_HERE, base::BindLambdaForTesting([&] {
    std::move(task).Run();
    done.Signal();
  }));
  done.Wait();
}

// v3 section 1, row 6: the app answers a device request from its own
// thread; one answer is taken, later ones and Deny change nothing.
TEST(CaptureConsentTest, DeviceConsentAnswersOnceFromAnyThread) {
  int answers = 0;
  std::optional<DeviceSelection> taken;
  DeviceConsent consent({"mic"}, {}, base::BindLambdaForTesting(
      [&](std::optional<DeviceSelection> selection) {
        ++answers;
        taken = selection;
      }));
  bool invalid = true;
  bool first = false;
  bool second = true;
  OnOtherThread(base::BindLambdaForTesting([&] {
    invalid = consent.Allow({"other", ""});
    first = consent.Allow({"mic", ""});
    second = consent.Allow({"mic", ""});
    consent.Deny();
  }));
  EXPECT_FALSE(invalid);
  EXPECT_TRUE(first);
  EXPECT_FALSE(second);
  EXPECT_EQ(1, answers);
  EXPECT_EQ((DeviceSelection{"mic", ""}), taken);
}

// The broker's Cancel on its sequence makes a later app answer, from another
// thread, a no-op: nothing is delivered.
TEST(CaptureConsentTest, CancelledConsentsTakeNoAnswer) {
  int answers = 0;
  DeviceConsent device({"mic"}, {}, base::BindLambdaForTesting(
      [&](std::optional<DeviceSelection>) { ++answers; }));
  DisplayConsent display(false, base::BindLambdaForTesting(
      [&](std::optional<DisplaySelection>) { ++answers; }));
  device.Cancel();
  display.Cancel();
  bool device_allowed = true;
  bool display_allowed = true;
  OnOtherThread(base::BindLambdaForTesting([&] {
    device_allowed = device.Allow({"mic", ""});
    display_allowed = display.Allow({{"node-1", "Screen", DisplaySurface::kMonitor}});
    device.Deny();
    display.Deny();
  }));
  EXPECT_FALSE(device_allowed);
  EXPECT_FALSE(display_allowed);
  EXPECT_EQ(0, answers);
}

// A display consent allowed from the app's thread delivers its selection
// once; audio only where the request allows it.
TEST(CaptureConsentTest, DisplayConsentAnswersOnceFromAnyThread) {
  int answers = 0;
  DisplayConsent consent(false, base::BindLambdaForTesting(
      [&](std::optional<DisplaySelection> selection) {
        ++answers;
        EXPECT_TRUE(selection && !selection->with_audio);
      }));
  bool with_audio = true;
  bool allowed = false;
  OnOtherThread(base::BindLambdaForTesting([&] {
    with_audio = consent.Allow({{"node-1", "Screen", DisplaySurface::kMonitor}, true});
    allowed = consent.Allow({{"node-1", "Screen", DisplaySurface::kMonitor}});
  }));
  EXPECT_FALSE(with_audio);
  EXPECT_TRUE(allowed);
  EXPECT_EQ(1, answers);
}

}  // namespace
}  // namespace alloy::capture
