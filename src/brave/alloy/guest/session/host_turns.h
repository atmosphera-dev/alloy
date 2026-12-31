// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_SESSION_HOST_TURNS_H_
#define BRAVE_ALLOY_GUEST_SESSION_HOST_TURNS_H_

#include <functional>

#include "base/time/time.h"
#include "base/timer/timer.h"
#include "brave/alloy/guest/session/control_queue.h"

namespace alloy::guest {
// What the host does in its turns. All of it runs on the host's thread.
struct HostWork {
  // Look at the current state and do what it asks for. True when that was
  // anything at all: it may be what another step, or this one, waits for.
  // |before| runs only while there is nothing to send, ahead of the native work.
  std::function<bool()> before;
  std::function<bool()> after;
  std::function<bool()> closing;
  std::function<bool()> finished;
  // One control message goes out or came in.
  std::function<void()> send;
  std::function<void()> receive;
  // The app is gone. Runs once.
  std::function<void()> lost;
};

// The host's loop, until |finished|. A turn is: native work, the host's steps, one
// message each way. The steps are not told what changed, so the host may only sleep
// after a whole turn in which nothing happened. From then on something has to
// happen to it, and there are three ways only: native work, control, or time. A
// step that waits for a time has to set a HostAlarm.
void RunHostTurns(int control, ControlQueue& outgoing, const HostWork& work);

// Wakes a sleeping host at a time that one of its steps waits for.
class HostAlarm {
 public:
  // |now| is the time that the step compared |when| with, so that no moment lies
  // between "not yet" and the alarm. None is needed for a time that has come. The
  // step may ask for the same time in each turn.
  void Set(base::TimeTicks when, base::TimeTicks now);

 private:
  base::TimeTicks when_;
  base::DeadlineTimer timer_;
};
}  // namespace alloy::guest
#endif
