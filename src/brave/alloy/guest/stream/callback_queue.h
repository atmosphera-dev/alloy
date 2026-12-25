// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_STREAM_CALLBACK_QUEUE_H_
#define BRAVE_ALLOY_GUEST_STREAM_CALLBACK_QUEUE_H_

#include <deque>
#include <functional>
#include <utility>

namespace alloy::guest::stream {

// State the app only needs the latest value of.
enum class CallbackStateKind { kNone, kCursor, kImeBounds };

struct CallbackTask : std::function<void()> {
  using std::function<void()>::function;
  bool terminal = false;
  CallbackStateKind state_kind = CallbackStateKind::kNone;
};

// The owner holds its mutex. A newer value releases the pending one of its kind
// and queues at its own event position, so a stalled handler retains at most one
// of each. The last value is never dropped: the guest sends state on change only.
inline void QueueLatest(std::deque<CallbackTask>& queue, CallbackStateKind kind,
                        CallbackTask task) {
  std::erase_if(queue, [kind](const CallbackTask& pending) { return pending.state_kind == kind; });
  task.state_kind = kind;
  queue.push_back(std::move(task));
}

}  // namespace alloy::guest::stream
#endif  // BRAVE_ALLOY_GUEST_STREAM_CALLBACK_QUEUE_H_
