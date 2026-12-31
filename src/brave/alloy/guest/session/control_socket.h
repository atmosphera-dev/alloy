// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_SESSION_CONTROL_SOCKET_H_
#define BRAVE_ALLOY_GUEST_SESSION_CONTROL_SOCKET_H_

#include "base/files/scoped_file.h"
#include "base/functional/callback.h"
#include "base/message_loop/message_pump_for_ui.h"

namespace alloy::guest {
// The control socket as something the native pump of this thread can wait for.
// The pump only knows "readable" and "writable" and would sleep, or spin, on a
// connection that is just gone. An epoll set in between is readable for that too.
class ControlSocket final : private base::MessagePumpForUI::FdWatcher {
 public:
  explicit ControlSocket(int socket);
  ~ControlSocket() override;
  ControlSocket(const ControlSocket&) = delete;
  ControlSocket& operator=(const ControlSocket&) = delete;

  // What ends a sleep: input and the end of the connection, or, for a host that
  // closes and does not read any more, only its end. After that end: nothing.
  enum class Interest { kInput, kEnd, kNone };
  // Runs |ready| when that came, as long as the pump runs and until Ignore().
  void Watch(Interest interest, base::RepeatingClosure ready);
  void Ignore();

 private:
  void OnFileCanReadWithoutBlocking(int) override;
  void OnFileCanWriteWithoutBlocking(int) override {}

  const int socket_;
  const base::ScopedFD set_;
  Interest interest_ = Interest::kInput;
  base::RepeatingClosure ready_;
  base::MessagePumpForUI::FdWatchController watch_{FROM_HERE};
};
}  // namespace alloy::guest
#endif
