// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef NET_BASE_ALLOY_APP_NETWORK_POLICY_H_
#define NET_BASE_ALLOY_APP_NETWORK_POLICY_H_

#include "url/gurl.h"

namespace net {

inline bool IsAlloyAppHttpUrl(const GURL& url) {
  return url.is_valid() && url.SchemeIsHTTPOrHTTPS() && !url.has_username() &&
         !url.has_password();
}

}  // namespace net
#endif  // NET_BASE_ALLOY_APP_NETWORK_POLICY_H_
