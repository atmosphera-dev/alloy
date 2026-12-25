// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_DEVTOOLS_CDP_GATE_H_
#define BRAVE_ALLOY_GUEST_DEVTOOLS_CDP_GATE_H_

#include <string>
#include <string_view>
#include <vector>

namespace alloy::guest::devtools {

struct CdpGateResult {
  bool allowed = false;
  // The command's own id as JSON, or null when it had none that JSON can repeat.
  std::string id_json;
  std::string method;
  // Set when allowed: the only text that may be dispatched. Rebuilt from the
  // value that was checked, with nothing but "id", "method" and "params", so
  // Chromium's own parser can't read anything this gate didn't see.
  std::string command_json;
  std::string refusal_error_json;
};

// Evaluates a raw JSON-RPC CDP command against the guest default-deny
// allowlist. Refused or malformed commands return allowed == false with a
// structured JSON-RPC error payload (code -32601) that repeats the given id.
CdpGateResult EvaluateCdpCommand(std::string_view json);

// Returns the documented CDP domain groups allowed in guest sessions.
std::vector<std::string_view> GetGuestDevToolsDomainGroups();

}  // namespace alloy::guest::devtools

#endif  // BRAVE_ALLOY_GUEST_DEVTOOLS_CDP_GATE_H_
