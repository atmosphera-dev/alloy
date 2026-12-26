// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef NET_COOKIES_ALLOY_COOKIE_CHANGES_H_
#define NET_COOKIES_ALLOY_COOKIE_CHANGES_H_

#include <stddef.h>

#include <utility>
#include <vector>

#include "net/base/net_export.h"
#include "net/cookies/canonical_cookie.h"

namespace net {

// Changes of stored cookies of site records. An addition replaces the row of the
// same cookie. The values are in the order in which AlloyCookieEndState() lists them.
enum class AlloyCookieOperation { kAdd, kUpdateAccessTime, kDelete };
using AlloyCookieChanges = std::vector<std::pair<AlloyCookieOperation, CanonicalCookie>>;

// Adds a change behind the first `fixed` ones, in place of those that it makes
// meaningless. Only the last state of a cookie counts, so the list does not grow with
// the number of writes.
NET_EXPORT void KeepLastAlloyCookieState(AlloyCookieChanges& changes, size_t fixed,
                                         AlloyCookieOperation operation,
                                         const CanonicalCookie& cookie);

// The same rule for a whole list, in an order that is safe to stop after any change:
// additions, then access times, then deletions. The cookie jar replaces a cookie by a
// deletion and an addition. In this order the old or the new one is always stored: a
// deletion that an addition of the same row follows is gone, and one of another row
// (the scheme or port of the source differs) comes after the addition.
NET_EXPORT AlloyCookieChanges AlloyCookieEndState(AlloyCookieChanges changes);

}  // namespace net
#endif  // NET_COOKIES_ALLOY_COOKIE_CHANGES_H_
