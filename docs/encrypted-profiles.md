<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Experimental encrypted profiles

`include/alloy/alloy_profile.h` exposes `AlloyProfile` and `AlloyKeySource` through
CEF's native translator. C clients use the generated
`include/capi/alloy/alloy_profile_capi.h`; C++ clients use the normal generated
CEF wrapper. Select the experimental API and perform the usual CEF API-hash
negotiation. The new types keep the Alloy prefix in wrapper identities and do
not change existing Cef wrapper names. These APIs may evolve while experimental.

## Lifecycle

`AlloyCreateProfile(path, password)` creates a new profile and unlocks it.
Existing paths are refused. The profile is made beside `path`, in a directory whose
name begins with `.alloy-creating-`, and moved to `path` once it is complete. If the
app ends before that, nothing is at `path`, and the next creation there removes what
was left. Such names are refused as a `path`. If another directory takes the place of
the new one while it is made, the creation is refused as far as Linux lets Alloy tell,
and nothing in there is changed. Later creations leave it alone as well, and are refused
while it is there: they remove only what looks like a creation that did not end. `AlloyOpenProfile(path)` opens an existing profile
while locked, reading only public bootstrap parameters. `UnlockWithPassword`
authenticates/decrypts the profile and returns false on failure; it never selects
another source or substitutes a fresh profile. `Lock` flushes completed writes,
revokes admission and wipes keys. Releasing the last profile reference locks it.

Operations are blocking and run on an embedder background thread. They can run
before `CefInitialize`, so profile bootstrap does not require constructing an
ordinary Chromium Profile or opening private preferences first. Have them return
before calling it: an unlocked profile then opens no file by itself until the engine
uses it, except for [decay](site-record-decay.md) that comes due. Browser-context
and native-store binding use the same original profile generation. See the
[SDK index](experimental-api.md) and [mode selection](profile-modes.md).

The states are LOCKED, UNLOCKED, TRANSITION and ERROR. LOCKED acknowledges that
engine-owned keys and admitted file access are gone. Only a
[change of the password](#changing-the-password) that is still deriving keeps its own
copies a moment longer. An in-flight unlock keeps
TRANSITION until its temporary keys are cleared. `Lock` during that operation
requests cancellation and returns false rather than acknowledging destruction
prematurely. A later completion cannot publish a cancelled unlock. State and
source callbacks can reenter safely; a concurrent unlock is refused while an
operation is still running. ERROR indicates a quarantined file-layer failure.
An explicit lock still wipes on a flush failure, while returning that failure.

The embedder owns clearing its input password strings and any credentials/key
copies in a custom provider. Alloy's password conversion writes into a single
owned buffer, rejects malformed UTF-16 and wipes that buffer; it does not use
generic conversions that leave extra freed password strings behind. The
one-shot password source wipes its own input on success, error and destruction.

### Changing the password

`ChangePassword(current, next)` gives an unlocked password profile another password. It
blocks about as long as two unlocks, so call it on a background thread, before or after
`CefInitialize`. The same password again is allowed and gets a new salt.

| # | Result | Which password counts | The profile afterwards |
|---:|---|---|---|
| 1 | `CHANGED` | The new one | Stays unlocked, contexts and pages go on. If a lock came during the writing, it follows at once |
| 2 | `WRONG` | The old one | Unchanged. Also for an empty or malformed `current` |
| 3 | `LOCKED` | The old one | Locked, or about to be |
| 4 | `FAILED` | The old one | Normally unlocked and unchanged: an empty or malformed `next`, a profile that has no password, a second call while one runs, a full disk. If the data that waited to be written before it could not be saved, `GetState()` is `ERROR`, as after any such failure |
| 5 | `UNCERTAIN` | The new one is in place, but the disk did not confirm it: after a loss of power it can be the old one. Never none | `ERROR`: lock and open again. Try the new password first, then the old one |

The call reads the present password first. Both keys from passwords are derived outside
of all locks; the profile key is unwrapped, compared and wrapped again only inside the
file layer. First everything that waits is saved, then the root goes out once more with
the new bootstrap. So if the program or the computer stops in the middle, exactly one of
the two passwords opens the profile. See
[how it is published](encrypted-record-files.md#another-bootstrap).

**A lock is accepted at any moment**, from the app and from Alloy, and the state does not
turn to TRANSITION because of the call. A lock does not wait for the derivations. Whoever
comes first wins: a lock before the writing gives `LOCKED`, and another unlock does not
bring the change back. Later the lock waits for the one short write, and the call says
`CHANGED`. After a lock that came first, the call still finishes the derivation it is in.
Until it returns it holds its copies of the passwords and the key it is deriving, but
never the profile key.

Alloy wipes its copies of both passwords and all keys on every way out. The app clears
its own strings. Alloy does not limit wrong tries; that is up to the app, as with
`UnlockWithPassword`.

**What a new password does not do.** Only the key is wrapped anew, the data is not
encrypted again, and the profile key stays the same. The old bootstrap is in no file of
the profile any more, but it can be left in old blocks of the disk, in a snapshot or in a
backup. Somebody who has such an old copy and the old password can still open that copy,
and with it the key, which also opens the profile of today. Tell the user so if the
password was seen: only a new profile helps then.

## Key sources and hierarchy

The engine `KeySource` interface yields a transient 256-bit KEK from public
source parameters. A random profile key is authenticated-wrapped by that KEK.
The existing encrypted catalogue wraps independent random per-generation site
keys; the file layer derives distinct lookup, metadata, naming and file keys.
See [authenticated record files](encrypted-record-files.md) for the shared
publication, deletion and integrity contracts.

The password source uses the **official Argon2 reference implementation** pinned
by Brave's DEPS at `62358ba2123abd17fccf2a108a301d4b52c01a7c`, through
`brave/third_party/argon2`. Its original source/license is retained; Apache-2.0
is selected from its Apache-2.0/CC0 grant. Format 1 uses Argon2id v1.3, 64 MiB,
three passes, four lanes and a random 256-bit salt. The existing no-threads
reference target schedules lanes serially without changing the result. Arena
deallocation always wipes memory, independently of the reference library's
internal-clear flag. No weaker KDF or plaintext fallback is selected on failure.

`AlloyCreateProfileWithKeySource` and `UnlockWithKeySource` use an explicit
embedder implementation of `AlloyKeySource`. Its synchronous `DeriveKey` gets a
borrowed 32-byte public salt and fills a borrowed 32-byte KEK buffer. It runs
outside the profile lifecycle mutex and is not retained by the profile. The
embedder owns its provider's credential policy and storage. Built-in password
profiles cannot be unlocked by substituting this external-source mechanism.
Native C callers transfer one counted source reference per refptr argument;
the generated C++ wrapper does this automatically. This is CEF's existing
reference-transfer contract, not a retained key-source lifetime in the profile.
The separate OS-keyring source uses the same engine contract. Provisioning is
separate from lookup: `KeySource::Create` defaults to `Derive` for password and
external sources, while Secret Service provisions only on creation. Unlock is
always lookup-only.

### Linux Secret Service

`AlloyCreateProfileWithKeyring(path, result)` selects the built-in OS-keyring
source. `UnlockWithKeyring()` returns `alloy_keyring_result_t`: OK, UNAVAILABLE,
LOCKED, MISSING or FAILED. MISSING includes an absent default collection or
profile entry; FAILED covers source mismatch, protocol, integrity and I/O errors.
Every failure refuses profile admission. Password and external APIs are still
explicitly selectable and cannot substitute for a stored keyring source.

This follows pinned Chromium's `FreedesktopSecretKeyProvider` Secret Service
protocol and `//dbus` access library (the upstream `gnome-libsecret` option name
does not mean that revision uses libsecret). It does not call OSCrypt or reuse
its global Safe Storage secret, KDF, fixed/basic fallback, KWallet selection,
automatic service activation or metrics. It requires an already-running provider
and unlocked default collection on the local Unix session bus. Locked keyrings
are errors: the embedder/user can unlock the keyring separately and retry.
Alloy never starts a daemon, creates a collection or launches an unlock prompt.

Each profile has a fresh random 256-bit KEK. The existing random source salt is
its opaque lookup ID; attributes contain only `application=alloy`,
`xdg:schema=org.alloy.ProfileKey.v1` and `profile=<64 hex digits>`. The label is
`Alloy profile key`; no path, domain, profile name, history or password is exposed
to keyring labels/search attributes. Creation refuses duplicate matches and
reads back the committed secret. Lookup refuses missing/ambiguous entries,
malformed secrets, incorrect session binding or unexpected protocol responses.
Deleting the entry makes the profile inaccessible; unlock never regenerates it.
An interrupted/failed profile creation can leave an unreachable opaque keyring
entry; it cannot create a working plaintext/fixed-key profile or replace an
existing profile's key.

Each blocking operation uses a private D-Bus connection, resolves the existing
unique service owner once, disables activation on requests, bounds each call to
three seconds, closes its Secret Service session and shuts down the connection.
The local `plain` Secret Service session is the same transport used by Chromium;
the session bus and provider are trusted with the KEK. Engine-owned key buffers
and serialized secret byte arrays are cleansed before release. No source key or
connection is retained across calls; normal profile lock revocation/wiping is
shared with the password source. Locking Alloy does not lock the user's entire
keyring or erase its persistent entry. Keyring backup/OS access policy remains
the provider's responsibility. Wakaba uses password profiles, not this source.

## Bootstrap and profile-private state

The root's public bootstrap is 56 source-descriptor bytes followed by an 80-byte
authenticated profile-key envelope. The descriptor contains big-endian format,
source kind, Argon version/memory/pass/lane fields and 32 salt bytes. Format-1
password parameters must match exactly; other source kinds have zero KDF fields.
Unknown versions, changed parameters and oversized descriptors are rejected
before KDF work or provider callbacks. Both the wrapped key and authoritative
root authenticate this descriptor. A changing bootstrap cannot bypass source
authentication during an unlock: one that was replaced between reading it and opening the
profile fails the unlock, which can be repeated.

Profile-private files live in a separate encrypted namespace with profile-derived
keys. It has a reserved non-domain catalogue kind and opaque HMAC directory;
it never appears in the site-record list and cannot be site-deleted. Deleting
all site records leaves profile-private settings intact. This is the same
coordinator/catalogue/root protocol, not another authoritative index or a
plaintext installation envelope. Site record domains and all private metadata
remain encrypted; there is no shared empty-domain record for opaque principals.
Private capabilities are limited to explicit profile settings, certificate,
custom-filter, dictionary and asset purposes. Site activity purposes (including
cookies, history and site settings) cannot open that tree, and site records
cannot issue profile-private purposes. This scope check is enforced at file
admission as well as capability issuance.

Wrong credentials fail without admitting reads or writes. A corrupted
authoritative root fails without repair, raze, old-root selection or native
plaintext fallback. Record HMAC names cannot be tested by plain domain hashes.
All engine-owned profile, record and file keys are wiped on lock, including
retained old handles. Forgotten password data has no recovery mechanism.

## Native contexts and site settings

After `CefInitialize`, call `AlloyCreateEncryptedRequestContext` on browser UI
with the explicit unlocked profile. Its boolean return means queued; the
callback supplies a context only with `ALLOY_SETTINGS_OK`. Native preferences
use that profile's original settings projection before Profile construction,
without an ordinary Preferences file or parent-profile fallback. CEF sharing
preserves the same native owner.

Permissions/content settings, host zoom, Shields settings/seeds, preferred link
handlers and managed-origin configuration use their site's record. Explicit
non-site configuration, including global search choice and profile attributes,
uses the encrypted profile-level namespace. Process-wide Local State is always
memory-only; install-wide startup settings are embedder inputs.

`AlloyProfile::DeleteSiteRecord` queues key-first deletion on UI and acknowledges
only after native documents, workers, grants and generated references retire.
Unrelated records and user-selected external files are preserved. `LockAsync`
revokes the original context's keys, native owners and preference caches before
completion. Unlocking does not reauthorize an old context.

`ListSiteRecords` returns owned domain/last-visit snapshots, `GetSiteRecordDetails`
the size and cookie counts of one record; `DeleteAllSiteRecords`
holds a write/create fence through whole-profile site retirement, not through
navigation. Profile-wide configuration survives. See [site records](site-records.md)
for callback ordering and the honest deletion boundary. [Decay](profile-decay.md)
is persisted policy; [idle/auto-lock](profile-auto-lock.md) is runtime policy.

### Site stores and their lifetime

`RecordStores` (`brave/alloy/site_records/record_stores.h`) is the one owner of
native databases kept in site records, one instance per unlocked generation.
`content/browser/alloy_record_stores.h` is the one way to reach it. It returns
nothing for memory-only and stateless contexts, for partitions other than the
default one and for a locked profile, and it names no record for embedded,
nonce or opaque storage keys. A store that does not ask stays in memory.
**Cookies, localStorage, storage buckets and IndexedDB use it.**

The native object that owns a database holds a `RecordShard` until the database
is closed. One store of a record is open at a time; the next open waits.

| # | Event | Order |
|---|---|---|
| 1 | Lock or quit | Contexts end, every store closes and saves, settings are flushed, keys are wiped |
| 2 | Last profile reference dropped | The profile stays unlocked until the stores of its ended contexts have closed |
| 3 | Deletion, delete-all, decay | The key goes first, so an open store can only fail. Completion waits until the site has no open store |

A lock asks the cookies first, because their last changes are nowhere else yet, and the
other stores when those are saved, at the latest after one second. Every publication
makes all of the profile durable that has reached the record files, and waits for the
one before it. A `localStorage` change that still waits for its commit is not in it.
So while stores close, only data of the user may cost a publication of its own; what
the browser notes down for itself goes with the last one or is left out.

Damage in the record of one site closes that record and
[costs that site only](site-records.md#a-damaged-record). First every request to it is
refused, then its documents end, and only then the cookie jar, which loads the cookies of
all sites together, goes on without it. Damage of what all sites share, or an I/O error
while saving, ends a profile in the order of row 1: pages, contexts, stores, keys. The files are closed before that begins. Until its context ends a page keeps all
its services, also those Chromium creates only now, because their callers expect
them. Whether a service may be created depends on the life of the context, which only
browser UI ends (`NativeProfileConfiguration::admitted()`), and never on the files.
A service on closed files gets refusals. It never falls back to memory or to a plain
file. A page of such a profile gets nothing new from outside it any more, from the
moment the files close: no program is started, and no permission, capture or native
grant is given (`ServiceCreationGate::AllowsNewGrants()`). `OnLocked` and the result of a
lock report the error.

Rows 1 and 2 wait until everything is saved, on a slow disk as well. They
give up once nothing has been written for 30 seconds, because then a store hangs, and
before the system sleeps after two seconds, also when a lock is already running. The keys are wiped then anyway, and
the lock reports an I/O error instead of success. Row 3 has no time limit of its
own. A lock or quit does not wait for a deletion: it ends the contexts below it, and
gives up on a store at the same limit. The deletion then ends too and reports
CANCELLED. The key of that site is destroyed, and the next unlock removes its files.
A delete-all stops there: sites that it had not reached keep their data, so call it
again after the unlock. The lock answers for itself: OK when the keys are wiped and
everything that it had to save is saved, whatever became of the deletion.

### Cookies

Each site record holds its own native cookie database (`Cookies`, cookie store
purpose). It is opened and written only by the browser process
(`record_cookie_store.h`). The cookie jar lives in the network process and
reaches it through `network.mojom.AlloyCookieStore`, which carries cookies and
never a key, a file or a path.

| # | Cookie | Where |
|---|---|---|
| 1 | With an expiry time, first-party, also `HttpOnly` and partitioned to its own site | Record of the cookie's own domain, so a redirect hop has its own record |
| 2 | Session cookie, and every cookie of a site whose setting is "session only" | Memory, ends with the context |
| 3 | Of embedded state: partitioned to another site, below a cross-site ancestor, or with a nonce | Memory |
| 4 | Of memory-only and stateless contexts and of other partitions | Memory, or refused |

- **Loading.** A request waits until the cookies of its site are read. They go
  ahead of the background load of all other sites, which reads one site at a
  time. A site without a cookie database is answered without opening one.
- **Errors.** A load that fails is never answered with "no cookies". The profile
  closes with an error, the request ends with its context, and the database stays
  as it is: record mode never erases or recreates one.
- **Saving.** A save starts about one second after the first change and before a
  lock, for all sites in one publication. Only one save runs at a time. What changes
  meanwhile goes into the next one, so a flush, a deletion or a lock waits for two
  saves at most. If the database of a site is still being opened, it waits for the
  save with that site's changes, and other sites can save more often meanwhile. When
  a save fails, no flush is answered as if it had worked. A killed process loses the
  changes of the last second and of a running save, and changes of a site whose
  database was still being opened. The databases do not sync by themselves: a
  publication is the content of all files at one moment, so SQLite recovers as after
  a process end.
- **Renewal.** A cookie that a site renews is the old or the new one after a kill, never
  gone because it was renewed. The cookie jar replaces a cookie by a deletion and an
  addition; the network process sends only what a task ends in, additions first, and an
  addition replaces the row in the database in one step.
- **"Session only" sites.** Their cookies are never written, so nothing is left
  after a crash or a kill either. When the setting is chosen for a site that has
  stored cookies, they are deleted from the record with the next save, about a
  second later, and stay usable until the session ends. If the process ends before
  that is saved, they stay in the record until the site's cookies are loaded again.
  That load drops them before any request can use them.
- **Full disk.** The profile stays open. Changes that were refused stay in memory
  and go into the next save after there is room: a new change, a flush or a lock is
  the occasion, nothing retries by itself. If the profile closes while the disk is
  still full, they are lost, and a cookie that was deleted or replaced meanwhile can
  be back with its old value.
- **Network process crash.** The new process loads only after every message of the
  old one has been handled and saved.
- **Deletion.** The network process ends its part with a flush through the same
  pipe. Older writes have then been seen, and refused, before the site can get a
  new record.

### Storage buckets

The quota table stays Chromium's in-memory one. The buckets of each site are also
listed in the encrypted `buckets` file of that site's record: storage key, name,
id, expiry, persistence, quota, durability, use count and times. No file outside
the records lists sites or buckets. The table is filled from all records at its
first use after unlock. One unreadable list fails the whole table, because a
shorter one would look like deleted data.

Creating, changing or deleting a bucket is durable before the page gets its
answer. Access times and use counts follow within 30 seconds, for all sites in one
publication, and may be lost at a lock or a kill; they only order evictions. A kept bucket has a random id that
never changes, which also names its files in other stores of the record.

Only first-party keys are kept, by the rule above. After a deletion no bucket can
be created or changed until it has finished, and a late change never makes a new
record. A site whose cookie setting is session-only keeps nothing: its buckets stay
in memory, and rows from before the setting changed are removed when the table is
filled, before a page can read them.

An encrypted context has the storage limits of Chromium's incognito mode: 15 to
20 percent of the memory for all sites, and a third of that for one. Cache Storage
and managed file systems count too and are still in memory. A larger write fails
with the native `QuotaExceededError`. Memory-only contexts have the same limits.

### IndexedDB

A kept bucket's databases live in its site's record, in a directory named by the
bucket id. They use Chromium's SQLite backend only, which is also what every
memory-only context uses; LevelDB is never opened in a record. Blobs are stored
inside the database. All buckets of one site share one `RecordShard`.

- **Commits are durable when the page hears of them**, also with the default
  `relaxed` durability. Records publish a file only when it is synced, so every
  transaction uses `synchronous=FULL`.
- **Which blobs are open** is noted in the database only by the next write
  transaction, because nothing else needs it. The next open removes such notes.
- **Damage is an error, never an empty database.** Nothing is recovered, razed or
  recreated, and `indexedDB.databases()` fails instead of leaving a database out.
  A damaged database closes its site with an integrity error. Only a database
  whose first version was never committed is replaced.
- **A full disk** fails the transaction. The profile stays open.
- **A blob over the site's limit** is refused before any space is reserved for it.
- **Lock and quit** abort open transactions and leave each write-ahead log as it
  is, also one that is just being copied into its database. So closing does not
  depend on how much was written. The next open reads the log.
- Usage counts the files of the bucket. `navigator.storage.estimate()` therefore
  includes data that has not been opened since the unlock.

`content/browser/indexed_db/instance/alloy_record_databases.h` does all file work.
The names it uses mean nothing outside the record. `alloy_record_indexeddb_unittests`
watches every C library call that takes a file name while it runs each path, and
fails if one names anything outside the encrypted profile.

A session-only site's databases stay in memory. What it stored before the setting
changed goes with the session, at the next open, or when the quota table is filled
after an unlock, always before a page can read it. A page that was already open
when the setting changed goes on writing its IndexedDB and localStorage to the
encrypted record until it closes.

Data of embedded, nonce and A-B-A frames, other partitions, memory-only and
stateless contexts stays in memory, as before.

### localStorage

All first-party origins of a site share one native SQLite database in the site's
record. It is always SQLite, whatever the LevelDB rollout says, and it runs in the
browser process: the storage service never gets files or keys. The code is
`content/browser/dom_storage/alloy_record_local_storage.h`.

| # | Case | What happens |
|---|---|---|
| 1 | Open and close | The database opens when a page first uses localStorage, not for every document. It closes 10 s after the last such page is gone, at once when 16 others already wait like this |
| 2 | Save | As in Chromium: about 5 s after a change, at once when the last page is gone. Every commit is durable (`synchronous=FULL`). A killed browser can lose what was not yet committed |
| 3 | Lock, quit, context released | The pipes of all pages are read to their end, then everything is committed and the database is closed. Its log is left for the next open to read, because emptying it takes most of the time |
| 4 | Damage | The site is closed. The page gets no answer and ends, the file is not changed, and no empty or in-memory database takes its place |
| 5 | Full disk, site with a database | The profile stays open. New or longer values are refused the way values over the quota are. Values accepted just before are written when there is room, but are lost if the site or the profile is closed first |
| 6 | Full disk, site without a database | The page sees empty storage and every value is refused. That lasts until its pages are closed, also when there is room again |
| 7 | Full disk, and the site's database needs a new log file before it can be read. Rare, because a closed database keeps its empty log | The profile stays open. The page waits for its first answer, because empty storage would look like deleted data. Opening is tried again every 5 s and once more by a lock. If there is still no room then, what the page has sent is lost, and the stored values stay |
| 8 | Clearing, for example `Clear-Site-Data` | Removes the values also from the file. On a full disk it can fail, and Chromium's clearing has no way to report that. Deleting the site record can fail too when the disk has no room at all, so look at its result |
| 9 | Site set to "session only" | Stays in memory. What the record holds from before is deleted when a page of the origin next opens |
| 10 | Embedded sites, nonce and cross-site-ancestor keys, other partitions, memory and stateless contexts | Never reach a record |

sessionStorage stays in memory in the storage service. It ends with its tab and is
never restored after a restart. A page may also use localStorage for the first time
while the profile begins to close: its value is saved.

### Native first-party working state

Deletion also retires the native working state of every attached request context, not
just encrypted files. It goes by the site, so a site without a record is cleaned the same
way, and the deletion of all sites ends with one pass for every site. Both go through the
same steps in the same order. A captured record lease closes admission
before teardown. Replacement admission opens only after the native owners and
the record coordinator finish; a context created during deletion observes the
same shared admission block. Old documents, pending navigations and retained
storage endpoints cannot adopt the replacement lease.

| # | Native state | Retirement owner | Every site |
|---|---|---|---|
| 1 | Cookies, including partitioned cookies and bound script-cookie endpoints | Native network context and cookie store | The whole jar |
| 2 | localStorage and sessionStorage, including namespace clones | The record's localStorage, and the DOM storage service for the rest; old area endpoints are disconnected | The same, each `http(s)` origin |
| 3 | IndexedDB, Cache Storage, OPFS, managed filesystems and quota metadata | Native quota clients, with deletion statuses joined | The same, each `http(s)` origin |
| 4 | Service workers, script resources and dependent background registrations | Existing worker teardown and native storage deletion | The same, each `http(s)` origin |
| 5 | HTTP and No-Vary-Search caches | Native resource and isolation-key ownership | Both caches as a whole |
| 6 | Generated code, media salts and persistent origin-trial working state | Record-owned native service instances, and those of embedded sites | The same, each `http(s)` origin |
| 7 | HSTS, server properties, Reporting/NEL configuration, auth, DNS and client-certificate decisions | Typed native network owners; unrelated sites and proxy authentication are preserved | All but proxy authentication and the HSTS list that comes with the browser |
| 8 | History, visited-link projections, favicon mappings and download metadata | Native history, favicon and download owners; mappings without a history visit are included | All of `http(s)` addresses. An entry of a download that the app declared stays |
| 9 | Notifications and CDM working files | Native endpoint and data retirement; this does not enable persistent CDM licenses | The same, each `http(s)` origin |

The existing targeted transport barrier drains old network writers before
native data is removed. It also retires CORS preflight, shared-dictionary and
connection state, TLS sessions included. For one site its connections are closed. For
every site they are shared with the app's own requests, so idle ones are closed, and one
in use ends with what it carries and is not used again. Native failure or a dropped
storage reply is not reported as successful deletion. Another site's own data remains
intact, including shared
favicon content still referenced by that site's pages. User-selected external
files are never deleted by this operation.

Generated-code caches currently use a bounded-admission fallback, not a global
entry LRU. One process-wide pool reserves at most 80 MiB of native cache
capacities, matching Chromium's default disk code-cache size. Each cache bundle
reserves 16 MiB: a 4 MiB limit for each of JS, Wasm, the JS memory front-cache
and the persistent/source-keyed collection. Thus at most five bundles are
admitted across records, contexts and partitions. Capacity returns only after
native cache shutdown runs. Additional caches are refused while full; pages
still execute normally, without those optional cached compilations. Chromium's
native no-cache host acknowledges lookups as
misses rather than disconnecting a live renderer. A later binding can acquire
capacity released by native shutdown; existing no-cache bindings remain valid.
This is cache-capacity accounting, not a total-process RSS bound. Other record state
is neither evicted nor recreated to make room. Entry-level size-triggered LRU
is tracked in [issue 13](https://github.com/atmosphera-dev/alloy/issues/13).

The profile and context embed-list accessors share the same encrypted owner;
guest context accessors use memory only, and stateless access is refused. See
[embed-list settings](embed-list-settings.md) for callback, validation and
publication semantics, and [the system-state boundary](stateless-contexts.md#user-level-system-state)
for fontconfig indexes outside Alloy profiles.

## Verification consumers

Persisted, embedder-configured decay and its unlock/periodic enforcement are
described in [site-record decay](site-record-decay.md).

`alloy_site_records_unittests` covers the hierarchy, production password source,
official Argon2id known-answer vector, wrong-password/locked behavior, encrypted
metadata/names, private-state persistence, real key clearing, provider reentry
and cancellation. The inherited file-layer crash/integrity tests still run.

`tools/profile_probe.py --check site-data` compares every kind of site data of seven
sites after quit, lock, kill, deletion and decay. `--check site-data-whole` lets a page,
a second tab, a worker and a service worker of each site write all stores at once while
the profile or a site ends. The server notes each finished write, and the next process
must find it. After a kill that holds for IndexedDB and buckets; cookies and
`localStorage` may miss their last moment. This check also covers damage to every file
of a store, also while pages navigate without a pause, to every file of a small profile
in turn, deleting a damaged site and opening it again, a full disk, session-only and
embedded sites, stores that stay in memory, and 300 sites, whose unlock and lock times
it reports. `--group` runs one part of it alone, here the one that damages every file:
`tools/profile_encrypted.py --out <build output> --check site-data-whole --group each-file`.

The group `password` changes the password while every store is written and a download
runs, kills the process at several moments of it, and locks the profile meanwhile in three
ways. Each time it checks that exactly one password opens, that it is the one the answer
names, and that nothing a page was promised is lost.

`tools/profile_probe.py --check core` is the native API proof on the assigned
build/test guest. It drives the generated C ABI and a C++ wrapper consumer
before `CefInitialize`, including custom provider transport/refcounts, Unicode
passwords, reopen, wrong credentials, cancellation, encrypted marker scans and
a corrupted-root refusal that preserves the on-disk files. It kills a process that
changes the password without a pause, at a random moment, 20 times
(`tools/profile_store_probe.py --kills` for more). It also runs the
generated C record-list callback after CEF initialization, including canonical
domains, settings-only records, delete-all completion, owned snapshot lifetime,
decay/idle configuration and locked cancellation.
The C++ embedded-profile consumer exercises the same copied catalogue.

`tools/profile_probe.py --check keyring` runs generated C ABI/C++ wrapper and
cold-process native consumers in an explicitly owned throwaway gnome-keyring on
a fresh private D-Bus session, private HOME/XDG directories and disk TMPDIR.
It proves five records with real SQLite, LevelDB and Simple Cache stores, record
files and profile-private settings survive create, lock, process exit and keyring
unlock; encrypted names/data contain no fixture markers; locked/missing/unavailable
providers fail without changing profile bytes; removed entries are not recreated;
an absent provider is not activated. The storage unit suite can run through
`tools/test_keyring.py --root <new-B-evidence-path> -- <suite argv...>` for actual
provider, per-profile isolation, missing-key and key-wipe tests. Without that
explicit private-session opt-in, tests requiring a provider skip rather than
access a real user keyring. Browser-store routing is covered separately by
`--check encrypted`, `--check embedded` and `--check delete`, not by the
key-source-only test. Run acceptance on the assigned `alloy-do-build` guest,
with its disk-backed workspace and TMPDIR, never on the source host.
