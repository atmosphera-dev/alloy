<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Experimental site records

One record groups a site's state by canonical registrable domain (exact host
for IPs/hosts without a registrable domain), independent of scheme and port.
Origins and StorageKeys inside that record retain their security boundaries.
Opaque, file, data and about principals get no persistent record.

A record holds the site's cookies with an expiry time, `localStorage`, IndexedDB, list
of storage buckets and settings. Its other data lives in memory and ends with the
context: [what an encrypted profile keeps](profile-modes.md#what-an-encrypted-profile-keeps).
Deleting or decaying a record removes both, also while its pages and workers still
write. A process that dies during a deletion leaves the site either complete or gone.
Complete does not include the last changes of cookies and `localStorage`, which any
[kill can lose](profile-modes.md#what-an-encrypted-profile-keeps).

## List

On browser UI after `CefInitialize`, call
`AlloyProfile::ListSiteRecords(callback)`. True means queued, not success.
`AlloySiteRecordsCallback::OnComplete(result, records)` supplies copied
`AlloySiteRecord` snapshots only on OK. Each has `GetDomain()` and
`GetLastVisit()` (Unix-epoch microseconds, zero if never visited) and `IsDamaged()`.
No order is promised. Listing does not create a record or count as a visit. Profile-wide
settings are not sites and never appear here.

Only a committed top-level document refreshes last visit. Listing, embedded
loads, scripts and background writes do not. Zero is never replaced by a
creation timestamp in public output; decay uses creation as its separate
fallback baseline for a never-visited record.

Locked/superseded operations report CANCELLED with no entries, not a partial
or replacement-generation catalogue. A copied snapshot is owned plaintext,
not continued record access. The embedder owns clearing copies on lock/deletion.
Native C owns each delivered record reference and frees userfree domain strings.

## What one record holds

`GetSiteRecordDetails(site_url, callback)` sums up one record under the same rules.
`AlloySiteRecordDetails` has the domain, `GetStoredSize()`, `GetStoredCookieCount()`
and `GetSessionCookieCount()`. OK without details means that the site has no record.
A deletion that begins meanwhile, of any site, cancels the request; ask again.

The size is that of the record's files before encryption: cookies, `localStorage`,
IndexedDB, buckets and settings, with the unused space of their databases. The files on
disk take more. What the site keeps in memory only is not in it, and `localStorage`
follows some seconds after the page wrote it. While a database is being written, the
size can be larger for a moment. Stored cookies are those with an expiry
time; the record keeps them unless a setting makes the site's cookies end with the
session. Session cookies end with the request context. Both are -1 if they are not known,
because the profile has no request context or the network process ended meanwhile.
Pages that the user visited are remembered in memory only and end with the context.

Ask when the user opens a site's entry. There is no such data in the list, because it
would have to read every record.

## A damaged record

Damage in what one site has stored costs that site, not the profile. Nothing of it is
repaired, shown as empty or deleted by itself.

| # | What | Behavior |
|---|---|---|
| 1 | The site | Its pages, frames, workers and grants end, as at a deletion. `OnBeforeClose` tells the app |
| 2 | Opening it | `OnLoadError` with `ERR_NETWORK_ACCESS_DENIED` (-138) |
| 3 | Requests to it from other sites | Refused the same way, because without its cookies and block rules the site would look like one that was never visited. The app's own requests in this profile too. Guard observers get `ALLOY_BLOCK_REASON_PARENTAL_POLICY_DENIED`, and the app's parental policy does not contain the site |
| 4 | All other sites, and the lock | Go on. A lock reports no error |
| 5 | The list | `IsDamaged()` is true. Damage is known once something has read the damaged file: at unlock for settings and the list of files, otherwise when a store is opened or by the background cleanup. There is no event. Ask after an unlock, after a page closed by itself, and after that load error |
| 6 | `GetSiteRecordDetails` | INTEGRITY without details |
| 7 | Settings of the site | Cannot be read or changed (INTEGRITY). What native code changes for it is not saved |
| 8 | Starting again | `DeleteSiteRecord`. Once its callback has reported OK, the site opens as a new one. After any other result it stays refused |
| 9 | Decay | Deletes it when its time is up, like any other record |
| 10 | The file is put back, for example from a backup | The site is whole again after the next unlock |

The mark is kept in memory only. Settings of a damaged site can still name another site
that was deleted meanwhile; they stay unreadable until the damaged one is deleted.
Damage of what all sites share, the root, the catalogue or the profile's own settings,
still [ends the profile](encrypted-profiles.md#site-stores-and-their-lifetime).

## Delete one

`DeleteSiteRecord(site_url, callback)` accepts an absolute URL and deletes its
whole record, not just that origin/path. Browser UI only; true means queued.

It clears everything that Alloy holds of the site. The record is one part of that, not
the condition for it: a site without one can still have cached answers, an HSTS entry or
history [in memory](encrypted-profiles.md#native-first-party-working-state). Its deletion
goes the same way and reports OK, and it gets no record until that is done. An address
that is no site is refused with INVALID.

Callback OK acknowledges durable wrapped-key removal, generated-reference
pruning and retirement of the site's live documents, workers and grants.
`files_pending=true` means unreadable opaque objects await unlink, not that
keys or old live access remain. Cleanup retries on unlock. CANCELLED means that the
profile closed first, also because of an error in what was saved for the other sites, that
a deletion of all sites was running, or that the same site was deleted while this request
waited. The site can be deleted all the same, as the list says once that has ended or
after the next unlock. Several sites can be deleted in a row, without waiting for the
answers.

A first page that is still loading ends, also if its site has no record yet. So does a
download from the site that is still running; its partial file goes. Files that the user
has saved stay.

Other records and explicitly selected external user files survive. The outer
site's considered-first-party list belongs to its record; generated references
to a deleted embedded site are removed too. A later record for the same domain
has a fresh key/generation even if its opaque directory name is the same.

Other sites go on during a deletion: their pages, their open requests and connections,
page loads that begin meanwhile, and settings that they read or change. The deleted
site is refused from the moment on which its key has ended. A setting that holds
several sites in one value can still show it to native code until the deletion reaches
the browser UI thread, but is never saved with it again.

## Delete all

`DeleteAllSiteRecords(callback)` fences profile record creation and writes,
retires every record through the single-record lifecycle, completes with an
empty site set, then lifts the fence. Navigation admission itself is not blocked.
Record creation/writes during the fence are refused; the shared native settings
journal also refuses preference mutations until retirement finishes. Reentrant
listing from the callback is ordered before fence release. A later visit creates
a fresh record with no old data. Profile-wide settings and key-source selection
survive. This is not a loop over an initial snapshot while concurrent tabs keep
creating records. Callback result and opaque `files_pending` semantics match
single deletion; overlapping delete-all requests report CONFLICT.

After the last record, and before the fence lifts, the same cleaning runs once more for
every site, in every context of the profile, also if there was no record at all. So
nothing is left of sites that never got one. Whatever of them is still going on ends: a
first page that loads, a download, and a frame in a page that stays, for example in a
local file. A step that fails is reported, and the fence lifts all the same.

Every site means what the web serves. The step leaves:

- what the app itself declared: [its requests and downloads](app-network.md)
- pages that are not `http` or `https`, for example on a scheme of the app, and what they
  load themselves
- proxy logins, the HSTS list that comes with the browser, and settings of the whole profile
- files that the user has saved, other profiles, and contexts that are not of this one

A page on a scheme of the app, or an internal one like `chrome://version`, gets a record
of its own once it is shown, as the list shows, and it ends with that record like any
other page. A page without an origin, for example because of `sandbox` in its
`Content-Security-Policy`, never gets one. It stays open as it is, also if a web site
has the same host, as `page://start/` and `http://start/`.
A request of the app to a site that has a record ends with that record too.

## Honest deletion boundary

Deleted or decayed data, including which site it belonged to, is unreadable
without the password/key. **Someone who knows the password and recovers leftover
raw drive blocks may recover traces of a deleted site.** Alloy does not rekey
the entire profile on deletion, promise SSD secure erasure, erase remote-server
observations or remove copies made by the embedder/user.

Record counts, ciphertext sizes and physical timestamps are not hidden. Opaque
keyed names cannot be guessed by hashing domains without a key. A complete old
profile backup, including its old root and wrapped keys, can restore old data;
there is no independent rollback/freshness anchor. See
[authenticated record files](encrypted-record-files.md#record-deletion-and-the-honest-boundary).
