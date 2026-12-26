// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "net/cookies/alloy_cookie_changes.h"

#include <algorithm>
#include <set>
#include <utility>

namespace net {

void KeepLastAlloyCookieState(AlloyCookieChanges& changes, size_t fixed,
                              AlloyCookieOperation operation, const CanonicalCookie& cookie) {
  const auto key = cookie.StrictlyUniqueKey();
  const auto replaced = std::remove_if(changes.begin() + fixed, changes.end(),
      [&](const auto& change) {
        return (operation != AlloyCookieOperation::kUpdateAccessTime || change.first == operation) &&
               change.second.StrictlyUniqueKey() == key;
      });
  changes.erase(replaced, changes.end());
  changes.emplace_back(operation, cookie);
}

AlloyCookieChanges AlloyCookieEndState(AlloyCookieChanges changes) {
  // From the end, so that the first change seen of a cookie is its last one.
  std::set<UniqueCookieKey> settled, accessed;
  AlloyCookieChanges last;
  for (auto change = changes.rbegin(); change != changes.rend(); ++change) {
    auto key = change->second.StrictlyUniqueKey();
    if (settled.contains(key)) continue;
    auto& seen = change->first == AlloyCookieOperation::kUpdateAccessTime ? accessed : settled;
    if (seen.insert(std::move(key)).second) last.push_back(std::move(*change));
  }
  std::ranges::reverse(last);
  std::ranges::stable_sort(last, {}, [](const auto& change) { return change.first; });
  return last;
}

}  // namespace net
