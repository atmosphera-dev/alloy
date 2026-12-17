// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef NET_BASE_ALLOY_GUARD_POLICY_H_
#define NET_BASE_ALLOY_GUARD_POLICY_H_

#include <string>
#include <string_view>
#include <vector>

#include "base/strings/strcat.h"
#include "url/gurl.h"

namespace net {

inline std::string AlloyGuardEndpointHost(std::string_view endpoint) {
  const GURL url(endpoint.find("://") == std::string_view::npos
                     ? base::StrCat({"https://", endpoint})
                     : std::string(endpoint));
  if (!url.is_valid())
    return {};
  std::string_view host = url.host();
  if (host.ends_with('.'))
    host.remove_suffix(1);
  return std::string(host);
}

inline bool CanonicalizeAlloyGuardHosts(std::vector<std::string>& hosts) {
  for (auto& entry : hosts) {
    if (entry.empty() ||
        entry.find_first_of("/\\?#@ \t\r\n") != std::string::npos) {
      return false;
    }
    // Only an IPv6 literal may contain colons; ports are not policy data.
    if (entry.find(':') != std::string::npos &&
        !(entry.starts_with('[') && entry.ends_with(']'))) {
      return false;
    }
    entry = AlloyGuardEndpointHost(entry);
    if (entry.empty())
      return false;
  }
  return true;
}

}  // namespace net
#endif  // NET_BASE_ALLOY_GUARD_POLICY_H_
