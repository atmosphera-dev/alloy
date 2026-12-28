<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Three request-context modes

Choose a mode explicitly per context. The choice is immutable; CEF sharing
retains the same mode/owner, not an independent session. No factory silently
falls back to the global context or another profile.

| # | Mode | C++ factory | State lifetime |
|---|---|---|---|
| 1 | Stateless | `AlloyCreateStatelessRequestContext(network_state, handler)` | Storage refused, including memory cookies, storage and caches. Each tab keeps only its URL-only Back/Forward stack until close |
| 2 | Memory-only | `AlloyCreateMemoryRequestContext(handler)` | Storage in RAM only, never read from a persistent parent or written to disk. Release every context/sharing reference to end the session |
| 3 | Encrypted | `AlloyCreateEncryptedRequestContext(profile, handler, callback)` | The explicit unlocked profile's encrypted records; only callback OK supplies a context |

The stateless/memory factories follow `CefRequestContext::CreateContext`
calling semantics and return null on refusal. Encrypted creation is asynchronous
on browser UI after `CefInitialize`. Its callback can report cancellation even
when the queueing call returned true. `handler` is optional in each factory.
Native C uses the generated snake_case equivalents.

Stateless `KEEP` permits context-lifetime managed network working state.
`CUT` uses a fresh managed DNS/socket/TLS/HSTS/auth generation for every new
top-level document, including reload and Back/Forward, not fragment/history-API
changes. Neither option enables storage. See [stateless contexts](stateless-contexts.md)
for the working-state and system-cache boundaries.

Encrypted lock retires original browsers, workers, grants and native caches.
Unlock with the chosen key source and create a new context; retaining an old
context cannot restore admission. A locked profile does not automatically
become a guest or stateless context. The embedder chooses that UI policy.

## What an encrypted profile keeps

| # | Data of a site | After a lock or quit | After a kill or crash |
|---|---|---|---|
| 1 | Cookies with an expiry time | Kept | The last second of changes, and a save that was still running, can be lost. Changes of a site whose database was still being opened can be older |
| 2 | `localStorage` | Kept | About the last five seconds can be lost |
| 3 | IndexedDB, also from workers and in named storage buckets | Kept | Every transaction whose `complete` event the page got is kept |
| 4 | Permissions, zoom, Shields and other site settings | Kept | Kept once their call has completed |
| 5 | Session cookies, `sessionStorage` | Gone | Gone |
| 6 | HTTP cache, Cache Storage, service worker registrations, managed (origin private) file systems, compiled code, history, favicons | Gone: in memory only | Gone |

Rows 1 to 3 hold for a site opened in its own tab. State of an embedded site stays
in memory, see below. So does everything of a site whose cookie setting is "session
only"; its new pages cannot use IndexedDB. A page that was already open when that was
chosen goes on writing IndexedDB and `localStorage` to the record until it closes. A
site that finds its IndexedDB but not its service worker registers it again on the
next visit, as after a partial clean-up in any browser.

A lock and a quit wait until the stores have saved everything, on a slow disk as
well. Before the system sleeps there is time for two seconds only, and a store that
hangs is given up when nothing has been written for 30. The lock reports an I/O error then, and changes not
saved by that time are lost like in a kill. Earlier data is never damaged by this.

All sites together may use 15 to 20 percent of the machine's memory size for storage,
and one site a third of that. Rows 3 and 6 (Cache Storage and file systems) count.
More fails with the standard `QuotaExceededError`. A full disk refuses new data before
it is written and leaves the profile open. If another program takes the room of data
that was already accepted, saving it fails, and the profile closes with an error.

Embedded state is memory-only unless an explicit considered-first-party entry
selects the embedded site's own real record. `AlloySetEmbeddedStateScope` must
run on browser UI before the context's first network document. Choose
`per-outer-site` (default, 30-second keepalive) or `per-tab` (tab plus outer site,
retired immediately on close or moving to a different outer site).

Copying in a page hands the content to the desktop clipboard, never the address of the
page. Clipboard managers can keep what they get. Guest pages use only the clipboard
that the app gives them.

Files deliberately selected through a native file picker remain external user
files, not site-record data. Fontconfig/dconf system-state boundaries are
documented separately; they never permit moving site state outside a record.
