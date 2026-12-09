// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/reference_clipboard_state.h"
#include "brave/alloy/guest/media/reference_wayland.h"

#include <sys/eventfd.h>
#include <sys/socket.h>

#include "base/files/scoped_file.h"
#include "base/scoped_environment_variable_override.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::reference {
namespace {
TEST(GuestReferenceClipboard, OlderCopyCannotReplaceNewerPublication) {
  ClipboardCopyOrder order;
  const auto older = order.BeginCopy(), newer = order.BeginCopy();
  EXPECT_TRUE(order.CanPublish(older));  // Starting a newer copy alone is not publication.
  ASSERT_TRUE(order.CanPublish(newer));
  order.Published(newer);
  EXPECT_FALSE(order.CanPublish(older));
  EXPECT_FALSE(order.CanPublish(newer));
  EXPECT_TRUE(order.CanPublish(order.BeginCopy()));
}

TEST(GuestReferenceClipboard, CancelledSourceKeepsCompletedOutgoingTransfer) {
  struct Transfer { int* source; int bytes; };
  int completed, pending;
  std::vector<Transfer> writes{{&completed, 7}, {&pending, 11}};
  CancelClipboardSourceTransfers(writes, &completed, true);
  CancelClipboardSourceTransfers(writes, &pending, false);
  ASSERT_EQ(1u, writes.size());
  EXPECT_EQ(nullptr, writes[0].source);
  EXPECT_EQ(7, writes[0].bytes);
}

TEST(GuestReferenceWayland, PendingRepaintRequiresReleasedSlotForBothSourceKinds) {
  WindowPicture picture;
  for (bool native : {false, true}) {
    picture.gpu = native ? std::make_shared<WindowGpuPicture>() : nullptr;
    EXPECT_FALSE(CanSubmitWindowPicture(true, false, true, &picture, true, false));
    EXPECT_TRUE(CanSubmitWindowPicture(true, false, true, &picture, true, true));
    EXPECT_FALSE(CanSubmitWindowPicture(true, false, true, &picture, false, true));
    EXPECT_FALSE(CanSubmitWindowPicture(true, true, true, &picture, true, true));
    EXPECT_TRUE(CanSubmitWindowPicture(false, false, true, &picture, true, false));
  }
}

TEST(GuestReferenceWayland, PendingAcquireFenceCannotHideConfigureTimeout) {
  // A connected but silent compositor keeps Run in startup. No real display
  // or GPU is needed to exercise the pending acquire path on the client.
  int sockets[2];
  ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets));
  base::ScopedFD peer(sockets[0]);
  base::ScopedEnvironmentVariableOverride socket("WAYLAND_SOCKET", std::to_string(sockets[1]));
  auto gpu = std::make_shared<WindowGpuPicture>();
  gpu->acquire_fence = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  ASSERT_GE(gpu->acquire_fence, 0);
  auto picture = std::make_shared<WindowPicture>();
  picture->gpu = gpu;
  WaylandWindow window;
  uint64_t now = 0;
  int ticks = 0, selections = 0;
  bool timeout = false;
  EXPECT_FALSE(window.Run("", [&] { return now; },
      [&](uint64_t) { ++selections; return picture; },
      [](const auto&, const auto&) { ADD_FAILURE() << "Unexpected presentation"; },
      [&](std::string event, std::string) { timeout |= event == "display-error"; },
      [&] {
        // One tick before the deadline prepares the pending fence. The next
        // exceeds the deadline; the final tick bounds the unfixed loop.
        now = ++ticks == 1 ? 100 : 10000101;
        return ticks == 3;
      }, {}, std::make_shared<InteractiveWindow>()));
  EXPECT_EQ(1, selections);
  EXPECT_TRUE(timeout);
}
}  // namespace
}  // namespace alloy::reference
