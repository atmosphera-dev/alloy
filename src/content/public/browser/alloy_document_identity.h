// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CONTENT_PUBLIC_BROWSER_ALLOY_DOCUMENT_IDENTITY_H_
#define CONTENT_PUBLIC_BROWSER_ALLOY_DOCUMENT_IDENTITY_H_

#include <optional>

#include "base/token.h"
#include "content/common/content_export.h"

class GURL;

namespace content {
class BrowserContext;
class NavigationHandle;
class RenderFrameHost;

// A site's noise identity is stored only when a page of it that did not fail is ready to
// commit. Until then a stored one is read, or else one is used that passes with the navigation.

// Whether that rule holds in `context`. Stateless contexts and guests keep nothing anyway.
CONTENT_EXPORT bool AlloyNoiseWaitsForPage(BrowserContext& context);
// Whether the noise identity of a page passes with its document instead of being the one
// stored for its site. So it is in a stateless context, and for a top page that failed: the
// site showed nothing, so nothing is stored for it, and what is stored stays unread. Frames go
// by their top page. Ask with the navigation until it commits, with the frame afterwards.
CONTENT_EXPORT bool AlloyNoisePassesWithPage(NavigationHandle* navigation);
CONTENT_EXPORT bool AlloyNoisePassesWithPage(RenderFrameHost* frame);
// What `navigation` uses for the site of `url` while nothing is stored for it. Each site of a
// redirect has its own. To be stored once the page of that site is there.
CONTENT_EXPORT base::Token AlloyPendingNoiseIdentity(NavigationHandle* navigation,
                                                     const GURL& url);
// What a request of `frame`, whose top page is or will be at `top_url`, uses while nothing is
// stored for that site: nothing may be stored by it. Empty for the requests of a page that is
// there, which has its identity, and for stateless contexts and guests. `top_page` is for the
// request of the top page itself. Without a frame that one is not known, but still passing.
CONTENT_EXPORT std::optional<base::Token> AlloyRequestNoiseIdentity(
    BrowserContext& context, RenderFrameHost* frame, const GURL& top_url, bool top_page);
// Browser-owned, document-lifetime noise identity. No URL/profile lookup or
// retained seed table. Subframes use the current outermost document's identity.
CONTENT_EXPORT base::Token AlloyDocumentNoiseIdentity(RenderFrameHost* frame);
// Pending-navigation identity, available before the native DocumentToken is
// populated. It is handed to document data after native commit-time reset.
CONTENT_EXPORT base::Token AlloyDocumentNoiseIdentityForNavigation(
    NavigationHandle* navigation);
CONTENT_EXPORT void AlloyCommitDocumentNoiseIdentity(
    RenderFrameHost* frame, NavigationHandle* navigation);
}  // namespace content

#endif  // CONTENT_PUBLIC_BROWSER_ALLOY_DOCUMENT_IDENTITY_H_
