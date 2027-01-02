// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CONTENT_PUBLIC_BROWSER_ALLOY_SITE_RETIREMENT_H_
#define CONTENT_PUBLIC_BROWSER_ALLOY_SITE_RETIREMENT_H_

#include "base/functional/callback.h"
#include "base/memory/weak_ptr.h"
#include "content/common/content_export.h"
#include "net/base/alloy_network_record_target.h"
#include "url/origin.h"

namespace content {
class BrowserContext;
class WebContents;
// UI-only. The context while it is in use, else null. A lock or damage does not wait for a
// deletion and can end its contexts between any two of its steps, also in the middle of
// an answer. What a context held in memory goes with it.
CONTENT_EXPORT BrowserContext* LivingAlloyContext(const base::WeakPtr<BrowserContext>& context);

// Native first-party backends join the same R13 barrier AFTER old documents,
// workers and network writers have drained, while new admission stays closed.
// Completion reports native deletion failure rather than acknowledging it. It always
// comes, and reports a failure when the context ends first.
CONTENT_EXPORT void RetireAlloyFirstPartyStores(
    BrowserContext* context, const net::AlloyNetworkRecordTarget& target,
    base::OnceCallback<void(bool)> done);

// UI-only, after durable key retirement. The browser supplies its native close
// action; content owns frame/worker enumeration and actual teardown completion.
// The predicate is engine-created record ownership, never renderer input.
// Preparation invokes no external callbacks. Prepare every native context of a
// shared settings owner before running any returned revocation/drain action.
CONTENT_EXPORT base::OnceClosure PrepareAlloySiteRetirement(
    BrowserContext* context, base::RepeatingCallback<bool(const url::Origin&)> owns,
    base::RepeatingCallback<void(WebContents*)> close_page,
    base::OnceCallback<void(bool, base::OnceClosure)> done);
CONTENT_EXPORT void RetireAlloySiteState(
    BrowserContext* context, base::RepeatingCallback<bool(const url::Origin&)> owns,
    base::RepeatingCallback<void(WebContents*)> close_page,
    base::OnceCallback<void(bool, base::OnceClosure)> done);
// Ends the documents and workers of a site as above, but leaves everything that is stored
// as it is, permissions included. For a site whose record cannot be read any more. `done`
// comes when they are gone, or with the context.
CONTENT_EXPORT void EndAlloySiteDocuments(
    BrowserContext* context, base::RepeatingCallback<bool(const url::Origin&)> owns,
    base::RepeatingCallback<void(WebContents*)> close_page, base::OnceClosure done);
}  // namespace content
#endif
