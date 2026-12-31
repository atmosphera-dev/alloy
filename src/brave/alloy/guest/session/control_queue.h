// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_SESSION_CONTROL_QUEUE_H_
#define BRAVE_ALLOY_GUEST_SESSION_CONTROL_QUEUE_H_

#include <deque>
#include <cerrno>
#include <poll.h>
#include <utility>
#include "base/auto_reset.h"
#include "base/functional/bind.h"
#include "base/pending_task.h"
#include "base/run_loop.h"
#include "base/task/current_thread.h"
#include "base/task/task_observer.h"
#include "brave/alloy/guest/protocol/session.h"
#include "brave/alloy/guest/session/control_socket.h"

namespace alloy::guest {
// One external-message-pump batch at a time. A slow peer stops further native
// pumping and command admission, not just socket draining. There is no queue
// quota or overflow failure. Callbacks enqueue without doing blocking I/O.
class ControlQueue {
 public:
  bool CanProduce() const { return pending_.empty(); }
  // True when native work ran.
  bool Pump(int control = -1, bool closing = false) {
    if (!CanProduce())
      return false;
    if (control >= 0 && !closing) {
      // A drained output batch owes control a read turn before native work can
      // produce again. HUP/errors also belong to the host's control loop.
      pollfd event = {control, POLLIN, 0};
      int ready;
      do { ready = poll(&event, 1, 0); } while (ready < 0 && errno == EINTR);
      if (ready != 0)
        return false;
    }
    // CEF's public pump uses RunUntilIdle too, but cannot yield when an event
    // is queued. Own this run level so the first output ends the native batch.
    base::RunLoop loop;
    base::AutoReset<base::RunLoop*> pump(&pump_, &loop);
    Batch batch({});
    loop.RunUntilIdle();
    return batch.ran();
  }
  // Sleeps until there is native work or something on |control|, only for a host
  // that has nothing to do and nothing to send. It sleeps inside the native pump,
  // which alone knows all its tasks, timers and handles, so nobody has to tell
  // this queue about them. Work that ends the sleep runs as one batch, like in
  // Pump(). Control never cuts such a batch short; it has its turn after it.
  void Rest(ControlSocket& control, ControlSocket::Interest interest) {
    CHECK(CanProduce());
    base::RunLoop loop;
    base::AutoReset<base::RunLoop*> pump(&pump_, &loop);
    control.Watch(interest, base::BindRepeating(&base::RunLoop::Quit, base::Unretained(&loop)));
    {
      Batch batch(base::BindRepeating([](ControlSocket* control, base::RunLoop* loop) {
        control->Ignore();
        loop->QuitWhenIdle();
      }, base::Unretained(&control), base::Unretained(&loop)));
      loop.Run();
    }
    control.Ignore();
  }
  bool empty() const { return pending_.empty(); }
  size_t size() const { return pending_.size(); }
  Envelope& front() { return pending_.front(); }
  void pop_front() { pending_.pop_front(); }
  void clear() { pending_.clear(); }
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
  // Notices the native tasks of one run of the pump.
  class Batch final : public base::TaskObserver {
   public:
    explicit Batch(base::RepeatingClosure first) : first_(std::move(first)) {
      base::CurrentThread::Get()->AddTaskObserver(this);
    }
    ~Batch() override { base::CurrentThread::Get()->RemoveTaskObserver(this); }
    bool ran() const { return ran_; }
   private:
    void WillProcessTask(const base::PendingTask&, bool) override {
      if (!std::exchange(ran_, true) && first_) first_.Run();
    }
    void DidProcessTask(const base::PendingTask&) override {}
    const base::RepeatingClosure first_;
    bool ran_ = false;
  };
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
