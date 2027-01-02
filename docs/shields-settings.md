<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Native Shields settings and seeds

Functional Shields controls remain native HostContentSettingsMap settings.
SitePrefStore classifies them using the native registered setting identities and
routes each site's preference fragments through that site's encrypted record.
It does not treat all `brave.*` preferences as a global exemption.

The native Shields service keeps a random base `farbling_token` in the site's
Shields metadata. Its native additional-container entropy and optional random
profile-session entropy affect the returned value without becoming a persistent
profile-wide seed from which a deleted identity can be reconstructed. Deleting
a record removes its base metadata; a subsequent explicitly fresh acquisition
gets a new random base. Other sites retain their own base values.

## When a site gets its seed

A seed is stored when a page of the site that did not fail is ready to commit, and
nowhere before. So an address that showed no page leaves no seed, and no site record
because of one: a name that does not exist, a refused connection, a bad certificate,
a request that the app or the guard refused, an error status with an empty body, a
load that was stopped, a site that only redirects, an address that becomes a
download. What such a site stores itself, for example a cookie in that response,
still makes its record.

| # | Who asks | What it gets |
|---|---|---|
| 1 | The request of a top page, whose reduced `Accept-Language` has a noise value | The stored seed, or a passing one that belongs to this navigation and this site. Each site of a redirect has its own. It is only in memory |
| 2 | A top page that did not fail, ready to commit | The stored seed. Without one, the passing seed of row 1 is stored, so the page and its request agree |
| 3 | A top page that failed, and the frames in it | A passing identity. A stored seed is neither read nor changed |
| 4 | Requests, frames and workers of a page that is there | The stored seed, which the page has made |
| 5 | Something fetched ahead for a page of another site | The stored seed, or a passing one |

If two views load a new site at once, the first one that commits stores its seed, and
both pages use it. The request of the other view then had another noise value, once.

One exception is left: a service worker that starts before its page commits makes the
seed of its site if none is stored, for example because Shields was off until then.

Stateless contexts and guests are unchanged: nothing in them outlives the context.

Shields usage, manual-action, domain-count and reporting-revision projections
are not functional settings. Alloy's native P3A compatibility entry points do
not inspect sites, update preferences, retain metrics or schedule reports. Their
zero/default preference registrations remain only for native reader/schema
compatibility; they do not create retained user values.

The browser blocked-event producer no longer increments global blocked counters
or retains their URL-dedup set. Its separate immediate event dispatch and native
allow-scripts-once behavior remain. The auxiliary bandwidth-savings predictor/
P3A tracker is not attached to WebContents and is not fed blocked events.
Legacy Android counter-import entry points do not import those counters; Linux
verification does not establish Android runtime behavior.

`ShieldsSettingsTest` uses the real native service, HostContentSettingsMap and
encrypted preference adapters to exercise two-site control/base-seed cold
readback, selective metadata deletion and fresh identity, native session-entropy
behavior, and functional changes without retained P3A state. The Strict-mode
assertion explicitly enables the native Strict feature, as its upstream test
does; production feature defaults are not changed.

These tests cover native settings/seed persistence and counter non-retention.
Renderer/worker copies of returned values still require actual context lifecycle
teardown. Native test stores model encrypted profile/local preferences; they do
not establish the production pre-profile Local State selector or the complete
encrypted CEF request-context/embedded-state behavior.

## Derived native cookie settings

The preference provider owns both base content-setting rules and its derived
cookie rules, including Shields-down and explicit sign-in exceptions. Base-rule
preparation calls the provider's injected dependent-projection callback before
any ordinary notification. The callback installs the derived maps and returns
their deferred publication. Ordinary native edits, clearing and preference
replacement use this same path; no observer event is needed to refresh a cache.
The provider does not subscribe to its own ordinary events to rebuild its maps.

During record retirement, the shared settings owner holds base and dependent
publications until the native drain completes. Native queries see the pruned
configuration while old-directory admission remains closed; ordinary preference
and content-setting observers receive no early event. Other sites' rules and
explicit profile-wide defaults remain separate. The native held-drain cookie
consumers also reconstruct the encrypted store and native services for readback.
