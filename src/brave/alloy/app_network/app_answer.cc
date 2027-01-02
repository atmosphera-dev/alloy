// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/app_network/app_answer.h"

#include "services/network/public/cpp/cors/cors.h"
#include "services/network/public/cpp/resource_request.h"
#include "url/gurl.h"
#include "url/origin.h"

namespace alloy {

network::mojom::FetchResponseType ResponseTainting(const network::ResourceRequest& request,
                                                   bool tainted_origin,
                                                   bool allowed) {
  using network::mojom::FetchResponseType;
  const auto& origin = request.request_initiator;
  if (!origin) return FetchResponseType::kBasic;
  if (!allowed && network::cors::ShouldCheckCors(request.url, origin, request.mode)) {
    return FetchResponseType::kCors;
  }
  if (request.mode == network::mojom::RequestMode::kNoCors &&
      (tainted_origin || (!allowed && !origin->IsSameOriginWith(request.url)))) {
    return FetchResponseType::kOpaque;
  }
  return FetchResponseType::kBasic;
}

bool RedirectTaintsOrigin(const network::ResourceRequest& request, const GURL& new_url) {
  return request.request_initiator && !url::IsSameOriginWith(new_url, request.url) &&
         !request.request_initiator->IsSameOriginWith(request.url);
}

}  // namespace alloy
