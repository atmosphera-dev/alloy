// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/session/host_turns.h"

#include <cerrno>
#include <poll.h>

#include "base/functional/callback_helpers.h"

namespace alloy::guest {
void RunHostTurns(int control, ControlQueue& outgoing, const HostWork& work) {
  ControlSocket socket(control);
  bool connected = true;
  bool idle = false;  // Nothing happened in the turn before.
  while (true) {
    bool happened = outgoing.CanProduce() && work.before();
    if (idle && !happened && outgoing.CanProduce()) {
      using Interest = ControlSocket::Interest;
      outgoing.Rest(socket, !connected ? Interest::kNone : work.closing() ? Interest::kEnd
                                                                        : Interest::kInput);
      happened = true;
    } else if (outgoing.Pump(connected ? control : -1, work.closing())) {
      happened = true;
    }
    if (work.after()) happened = true;
    if (work.finished()) return;
    if (!connected) {
      // Nobody is there to read it.
      if (!outgoing.empty()) happened = true;
      outgoing.clear();
      idle = !happened;
      continue;
    }
    // With output waiting no native work may run, so there is only the app to wait for.
    const bool sending = !outgoing.empty();
    pollfd event = {control, static_cast<short>(sending ? POLLOUT : work.closing() ? 0 : POLLIN), 0};
    const int observed = poll(&event, 1, sending ? -1 : 0);
    if (observed < 0 && errno == EINTR) {
      idle = false;
      continue;
    }
    if (observed < 0 || (event.revents & (POLLHUP | POLLERR | POLLNVAL))) {
      connected = false;
      idle = false;
      work.lost();
      continue;
    }
    if (event.revents & POLLOUT) work.send();
    if (event.revents & POLLIN) work.receive();
    idle = !happened && !event.revents;
  }
}

void HostAlarm::Set(base::TimeTicks when, base::TimeTicks now) {
  if (when <= now) {
    timer_.Stop();
  } else if (when != when_ || !timer_.IsRunning()) {
    timer_.Start(FROM_HERE, when, base::DoNothing(), base::subtle::DelayPolicy::kPrecise);
  }
  when_ = when;
}
}  // namespace alloy::guest
