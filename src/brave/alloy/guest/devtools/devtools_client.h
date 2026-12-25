// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_DEVTOOLS_DEVTOOLS_CLIENT_H_
#define BRAVE_ALLOY_GUEST_DEVTOOLS_DEVTOOLS_CLIENT_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

#include "brave/alloy/guest/session/extensions.h"
#include "cef/include/alloy/alloy_guest_devtools.h"

namespace alloy::guest::devtools {

class ClientState;

// One view's DevTools endpoints on the app side. An endpoint is used once;
// asking again after it closed starts the next one.
class Endpoints {
 public:
  Endpoints();
  ~Endpoints();
  // |connect| supplies the view's session endpoint, or nullopt once the view
  // closed. An endpoint that exists is returned without asking.
  using Connect = std::function<std::optional<ExtensionEndpoint>()>;
  CefRefPtr<AlloyGuestDevTools> Get(const Connect& connect);

 private:
  std::mutex mutex_;
  uint64_t next_attachment_ = 1;
  std::shared_ptr<ClientState> state_;
  CefRefPtr<AlloyGuestDevTools> current_;
};

}  // namespace alloy::guest::devtools

#endif  // BRAVE_ALLOY_GUEST_DEVTOOLS_DEVTOOLS_CLIENT_H_
