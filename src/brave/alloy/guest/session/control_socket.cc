// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/session/control_socket.h"

#include <sys/epoll.h>

#include <utility>

#include "base/check.h"
#include "base/task/current_thread.h"

namespace alloy::guest {
namespace {
epoll_event Events(ControlSocket::Interest interest) {
  epoll_event event = {};
  // The end of a connection is always reported.
  event.events = interest == ControlSocket::Interest::kInput ? EPOLLIN : 0;
  return event;
}
}  // namespace

ControlSocket::ControlSocket(int socket)
    : socket_(socket), set_(epoll_create1(EPOLL_CLOEXEC)) {
  // A host that cannot hear its app must not start.
  auto event = Events(interest_);
  PCHECK(set_.is_valid() && !epoll_ctl(set_.get(), EPOLL_CTL_ADD, socket_, &event));
}

ControlSocket::~ControlSocket() = default;

void ControlSocket::Watch(Interest interest, base::RepeatingClosure ready) {
  if (interest == Interest::kNone) return;  // It would be ready for ever.
  if (std::exchange(interest_, interest) != interest) {
    auto event = Events(interest);
    PCHECK(!epoll_ctl(set_.get(), EPOLL_CTL_MOD, socket_, &event));
  }
  ready_ = std::move(ready);
  CHECK(base::CurrentUIThread::Get()->WatchFileDescriptor(
      set_.get(), /*persistent=*/true, base::MessagePumpForUI::WATCH_READ, &watch_, this));
}

void ControlSocket::Ignore() {
  watch_.StopWatchingFileDescriptor();
  ready_.Reset();
}

void ControlSocket::OnFileCanReadWithoutBlocking(int) {
  // The callback may end this watch.
  const auto ready = ready_;
  if (ready) ready.Run();
}
}  // namespace alloy::guest
