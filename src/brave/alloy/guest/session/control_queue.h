// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_SESSION_CONTROL_QUEUE_H_
#define BRAVE_ALLOY_GUEST_SESSION_CONTROL_QUEUE_H_

#include <deque>
#include <cerrno>
#include <poll.h>
#include <utility>
#include "base/run_loop.h"
#include "brave/alloy/guest/protocol/session.h"

namespace alloy::guest {
// One external-message-pump batch at a time. A slow peer stops further native
// pumping and command admission, not just socket draining. There is no queue
// quota or overflow failure. Callbacks enqueue without doing blocking I/O.
class ControlQueue {
 public:
  bool CanProduce() const { return pending_.empty(); }
  void Pump(int control = -1, bool closing = false) {
    if (!CanProduce())
      return;
    if (control >= 0 && !closing) {
      // A drained output batch owes control a read turn before native work can
      // produce again. HUP/errors also belong to the host's control loop.
      pollfd event = {control, POLLIN, 0};
      int ready;
      do { ready = poll(&event, 1, 0); } while (ready < 0 && errno == EINTR);
      if (ready != 0)
        return;
    }
    // CEF's public pump uses RunUntilIdle too, but cannot yield when an event
    // is queued. Own this run level so the first output ends the native batch.
    base::RunLoop loop;
    pump_ = &loop;
    loop.RunUntilIdle();
    pump_ = nullptr;
  }
  bool empty() const { return pending_.empty(); }
  size_t size() const { return pending_.size(); }
  Envelope& front() { return pending_.front(); }
  void pop_front() { pending_.pop_front(); }
  void Push(Envelope envelope, bool sending_front = false) {
    if (pump_)
      pump_->Quit();
    auto first = pending_.begin();
    if (sending_front && first != pending_.end())
      ++first;  // Never alter the logical frame already being sent.
    if (envelope.message == Message::kDocumentStarted)
      EraseUnsent(first, Message::kTitle, envelope.owner.view);
    if (envelope.message == Message::kTitle) {
      for (auto it = first; it != pending_.end(); ++it) {
        if (it->message == Message::kTitle && it->owner == envelope.owner) {
          it->payload = std::move(envelope.payload);
          return;
        }
      }
    }
    // Only the latest state matters. It joins the back of the queue, so it
    // never overtakes the events that caused it. One that the app has to hear
    // before it hears that the page is hidden stays.
    if (envelope.message == Message::kNavigationState) {
      for (auto it = first; it != pending_.end(); ++it)
        if (it->message == Message::kAdvertsHidden && it->owner.view == envelope.owner.view)
          first = it;
      EraseUnsent(first, Message::kNavigationState, envelope.owner.view);
    }
    pending_.push_back(std::move(envelope));
  }
 private:
  void EraseUnsent(std::deque<Envelope>::iterator first, Message message, uint64_t view) {
    for (auto it = first; it != pending_.end();) {
      if (it->message == message && it->owner.view == view)
        it = pending_.erase(it);
      else
        ++it;
    }
  }
  base::RunLoop* pump_ = nullptr;
  std::deque<Envelope> pending_;
};
}  // namespace alloy::guest
#endif
