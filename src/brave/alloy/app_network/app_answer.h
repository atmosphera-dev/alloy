// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_APP_NETWORK_APP_ANSWER_H_
#define BRAVE_ALLOY_APP_NETWORK_APP_ANSWER_H_

#include "services/network/public/mojom/fetch_api.mojom-shared.h"

class GURL;

namespace network {
struct ResourceRequest;
}  // namespace network

namespace alloy {

// What a page may learn of the answer to `request`, by the rules that CorsURLLoader has for
// answers from the network. `tainted_origin`: a redirect on the way tainted the origin of the
// request, see below. `allowed`: the app lets this origin read the address all the same.
network::mojom::FetchResponseType ResponseTainting(const network::ResourceRequest& request,
                                                   bool tainted_origin,
                                                   bool allowed);

// Whether a redirect of `request` to `new_url` taints its origin: it leads from one foreign
// origin to another one.
bool RedirectTaintsOrigin(const network::ResourceRequest& request, const GURL& new_url);

}  // namespace alloy

#endif  // BRAVE_ALLOY_APP_NETWORK_APP_ANSWER_H_
