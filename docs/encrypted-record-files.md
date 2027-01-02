<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Authenticated record files

`brave/alloy/site_records/record_file_system.h` is the engine-owned encrypted
virtual filesystem used by record-store adapters. It is a persistence mechanism,
not browser store routing: browser-owned frame/navigation/worker ownership must
select a record and purpose before opening a native store. A renderer pathname,
resource URL or request header is never authority to choose a key.

## Ownership and keys

One `RecordFileSystem` owns an unlocked profile, its commit mutex and directory
lock. All adapters and handles in that profile share it. An independent owner,
including one in the same process, is refused by a lifetime directory-inode
`flock`. A directory descriptor remains stable across authoritative root
replacement. Relative physical operations use `openat`, reject symlinks, and
admit only regular ciphertext files. Nonblocking open prevents substituted FIFOs
from blocking before type validation. Profile/record directories are private
0700 directories and newly written objects have mode 0600.

The lifecycle owner supplies a random 256-bit profile key and a public bootstrap
envelope. Password/key-source derivation belongs above this layer. Profile HKDF
subkeys are separate for directory HMAC, catalogue encryption and record-key
wrapping. Each record generation has an independent random 256-bit key and
128-bit generation. The catalogue contains its authenticated wrapped-key
envelope, never a plaintext on-disk key.

Record directories use full HMAC-SHA-256 over the canonical R16 record domain.
`RecordDomainForPrincipal` resolves the browser-owned principal using Chromium's
scheme-independent SchemefulSite grouping. It does not merge security origins
or StorageKeys inside a record. Nonpersistent principals receive no persistent
record. A separately domain-separated profile-private HMAC namespace holds
catalogue objects.

A file gets a new random 256-bit file ID on creation, retained across rename.
Its HKDF key is derived from the record key, file ID, stable on-disk store tag
and record generation (`alloy-file-v1`). Chunk-map, namespace and native-name
HMAC subkeys are separately derived. Store tags are explicitly assigned format
values, independent of the in-memory C++ enum's ordinal ordering.

`SecretKey` is noncopyable and non-elidably clears its old value on move,
replacement, explicit revocation and destruction. Decrypted temporary pages and
decoded metadata nodes are wiped. There is no plaintext page/chunk cache in
this implementation. Lock revokes capabilities and clears every live helper;
closing the last handle also clears its helper before evicting it, including
when an application retains the closed handle object.

## Format v1

All integer encodings are big-endian. Physical names contain only opaque
lowercase hexadecimal IDs, apart from the nonsemantic fixed authoritative name
`root`. Native filenames, directory relationships, domains, creation/modification
times, logical lengths, revisions and all private metadata are encrypted.

Site catalogue kind 3 appends an encrypted Unix-microsecond last-visit value
to the record entry. The reader also accepts kind 1 (no qualifying visit stored,
so decay uses creation time). Profile-private kind 2 is unchanged. Updating a
site entry writes kind 3; older binaries cannot read those new entries.

| # | Structure | Encoding and authentication |
|---|---|---|
|1|Immutable object|A 4096-byte plaintext page/chunk plus the 16-byte AES-256-GCM-SIV tag. Its random 256-bit ID is its physical name; its parent stores the expected ID and SHA-256 ciphertext digest|
|2|Extent subkey/nonce|HKDF-SHA-256 derives a fresh per-object key from its encryption key, random object ID and `alloy-data-extent-v1` plus the fixed object-type tag. Nonce is the 32-bit type plus 64-bit chunk index. Each object seals once; every retry allocates a new ID and exclusive physical file|
|3|AAD|Format magic/version/algorithm, object type, length-delimited coordinator binding, random object ID, logical index and plaintext length. File binding includes profile/record/generation, stable purpose tag and file ID. Metadata/root/key-envelope types have distinct domains|
|4|COW maps|4096-byte encrypted path-compressed binary Merkle-trie pages. Leaves contain a 256-bit key and at most 3896 value bytes; branches contain a prefix/branch bit and two expected child ID/digest references. Prefix bounds and strictly increasing branch bits are validated. Updates copy only a search path, at most 256 branches|
|5|Encrypted namespace|Name lookup is HMAC over purpose, parent directory ID and length-delimited component name. The encrypted leaf stores those fields, type, modification time, file identity, logical length, revision and expected chunk-map root. Directory moves preserve descendant identities without rewriting their paths|
|6|Key envelope|Fresh 32-byte random wrapping ID followed by 32 encrypted key bytes and a 16-byte tag. Identity/generation binding and the separately domain-separated envelope type are authenticated|
|7|Authoritative root|Eight-byte magic/version/algorithm, fresh random 32-byte root ID, a 32-bit bootstrap length, public bootstrap, and a 4096-byte encrypted root plus tag. The entire public bootstrap is AAD-bound. The encrypted body holds the profile identity, publication revision and expected catalogue directory/root ID/digest. No recovery history or named backup is retained|

The public bootstrap is only key-source parameters, salts and the wrapped random
profile key. `ReadBootstrap` is explicitly unauthenticated; its caller must unwrap
the key and successfully open the authenticated root before trusting profile
contents. Root and key-envelope failures are errors, never an empty-profile
fallback.

Format-v1 arithmetic limits are 1 TiB logical length per file, at most
2^32−1 mutations per file ID and at most 2^32−1 root publications per profile.
Limit exhaustion is an explicit error, not counter wrap or nonce reuse. Random
IDs and exclusive creation detect physical collisions; failed/torn objects are
never reused. BoringSSL's operating-system RNG fails closed instead of selecting
a weak source. Whole-profile rollback does not restore an on-disk nonce counter:
new seals always obtain new OS randomness.

## Publication, handles and errors

The coordinator serializes admission, mutations, namespace changes, commit and
revocation. Its barrier admits callers in the order they came. Only a lock,
the retirement of a deleted record and the calls on files of cookie databases go to
the front of the line. Pages, deletions and locks wait for cookies, and a transaction
is dozens of small calls that rarely publish; others get in between two of them. A `Sync` that
waited while another publication covered its changes returns that result and
does not publish again; an error of that publication is an error for everyone
who waited. A lock and a deletion always publish. All handles to one file ID share a logical revision. Partial writes
authenticate old mapped chunks even on a full overwrite, then write fresh COW
extents/maps. A failed multi-chunk mutation leaves the prior in-process logical
root intact. Sparse absence is an authenticated map decision; a missing
referenced object is an integrity error. Shrink removes tail mappings and
reseals a zeroed partial tail. Extension cannot reveal old bytes.

Sealed objects wait in memory, as ciphertext, until the commit that publishes
them. An object that is replaced before that never reaches the disk, so a commit
costs what changed and not the size of the record. At most 8 MiB wait per
record. Beyond that they are written and fsynced early, but no root names them
before the next publication. Reads find waiting objects first. Deletion, lock
and any failed publication drop them.

Creating, renaming and removing names, and replacing settings, write their
objects before they change live state. If the disk refuses one of those, the
operation fails, nothing has changed and the profile stays open. A failure of
the publication that follows closes the profile, like that of any other.

`Sync` writes what still waits, fsyncs each object, then their directories. Each
of these steps is finished for all changed records before the next one starts,
so that many changed sites share the filesystem's own commits. It publishes the new file/
namespace/record roots in the encrypted catalogue, fsyncs a fresh opaque root
sibling, atomically renames it over `root`, then fsyncs the root directory.
Only the catalogue-selected roots are authoritative. Completed non-fsync writes
also publish on native Close; native rename commits its referenced data before
returning. Explicit profile Lock flushes completed changes before wiping and
returns any failure to its lifecycle owner.

Rename preserves file identity. Replacing or unlinking a name detaches existing
handles while preserving their ordinary open-file behavior. A detached handle
can never reinsert the name. Shared/reserved/pending/exclusive logical file
locks are coordinated across handles; pending writers block new readers. Native
adapters still implement their own higher-level ownership/transaction contracts.

Every copy-on-write update records which objects it replaces. They are unlinked
after the next root is durable, key-bearing catalogue pages first. Superseded
catalogue pages are individually unlinkable, never append-packed with live keys.
Removing or replacing a file walks that file's map only. Open detached files
keep their objects until their last handle closes or the profile locks, so
ordinary rewrites do not accumulate ciphertext history.

A killed process can leave objects that no root names. A full walk finds them:
it authenticates every map of the record and removes what is not reachable. It
runs at the first store open of each record. Reading site settings does not
start it, because their owner reads one file of every record after unlock. A
background thread of the open profile walks the records that nobody opens, one
at a time. It starts when the engine first uses the profile after an unlock, so never
before `CefInitialize`, whose sandbox check forks and does not bear another thread
that opens files. It is woken again when a removed file's map could not be read. A
record that fails for the moment does not hold up the others and is retried
with growing pauses, eight times at most. A lock stops any such walk between two
objects. Damage it finds counts like damage found by any other read.

Damage in a site's record closes that record at once, on the sequence that meets it
(`RecordInfo::damaged`, in memory only). Its keys go, its files and its catalogue entry
stay as they are, and calls for it answer `kIntegrity` while `failure()` is `kOk`. It
stays in the list of records, so the cleanup at unlock does not take its directory for
that of a deleted one. Publications leave it out. A store that finds nonsense in what it
could read says so with `ReportDamage`. Everything else is shared: damage in the root, in
the catalogue or in the profile's own record, and failed publications, close all files.
Whoever is refused afterwards has nobody to tell, so the coordinator tells its owner
itself, once for each site (`SetDamageObserver`) and once for the profile
(`SetFailureObserver`).

Unlock removes stale key envelopes and the directories of deleted records
before returning any record admission. It authenticates every namespace, not
every file map: a damaged map is an error when its record is first walked. A
deletion also walks the whole catalogue and lists its directory before it is
acknowledged.

An object that is missing, replaced, too short or on a bad sector is damaged. A read
that fails only because the process or the system has no file descriptor or memory
left says nothing about the object: an unlock fails and can be repeated, and an open
profile waits until there is one again, unless a lock is due.

Outside of a site's record, authentication/coverage failures latch an integrity error
and clear keys. A failed coordinator publication also closes admission and clears keys, including
an I/O failure before root rename: native namespace/file roots may already have
been staged, and later Sync/Close/Lock must never publish a refused operation.
A write error on a waiting object therefore surfaces at `Sync` and has the same
effect. Torn files are removed at once, or right before the same object is
written again if that fails. No ciphertext is sealed twice.
The original pre-rename error is retained; authoritative reopen is required.
Data-chunk COW failures before publication that leave logical roots unchanged
remain retryable. A
failure after root rename, or while retiring obsolete key-bearing pages, latches
`kCommitUncertain`, clears keys and requires reopen. There is no old-root choice,
silent raze, native plaintext fallback, parent-profile read or normal cache-miss
translation for these failures. A native adapter must preserve this distinction.

### Another bootstrap

`ReplaceBootstrap` puts another public bootstrap in front of the same catalogue, for a
[change of the password](encrypted-profiles.md#changing-the-password). It has the commit
barrier from the last look at a lock until the end, and goes in two steps.

1. If anything waits, an ordinary publication. If it fails, the files close as always.
   Whichever root is in place then has the old bootstrap, so the change is never
   uncertain because of it.
2. The root once more: same catalogue, next revision, new bootstrap. Nothing else is
   staged now. So a failure before the rename leaves the files open and unchanged, which
   no other publication does, and removes the unfinished file. After the rename it is
   `kCommitUncertain`, and the files close.

The bootstrap in memory changes only together with the file, and later publications write
the new one. Room for both steps is asked for before the first one; they may use the
reserve. `CheckBootstrapKey` tells whether an unwrapped key is the one of these files.
Both calls work on the profile key only under the barrier and never hand it out, so a
lock that is acknowledged has wiped every copy.

A rename that reports an error, but after which the unfinished file is gone, counts as
done and is `kCommitUncertain`. A file server can answer like that.

### A full disk

A store asks for room before it adds data. When less than the reserve of 32 MiB
would remain after everything that was accepted and still has to be written, the
write is refused with `kNoSpace`. That counts staged objects, buffered appends,
new entries of changed files, and the room to undo open SQLite transactions.
Nothing has changed then and the profile stays open. Reading,
truncating, renaming and removing still work, and so do settings, visits and
site deletion, which live on the reserve. Creating an empty file may use half of
it, because SQLite creates its log to read a database. Free inodes count too. A
filesystem that does not report its free space never causes a refusal.

SQLite sees `SQLITE_FULL`, the cache `FILE_ERROR_NO_SPACE` and LevelDB an I/O
error. If another program uses up the reserve between a write and its
publication, the publication fails like any other I/O error and closes the
profile.

## Record deletion and the honest boundary

Deletion closes admission under the commit barrier, durably removes the wrapped
record key and namespace reference, unlinks/fsyncs superseded key-bearing
catalogue objects, then revokes/wipes all handles and calls engine teardown.
The callback runs outside the mutex, with admission for the old directory still
closed. Only then are record data objects unlinked. The result is `deleted` or
`deleted-files-pending`; orphan cleanup retries at unlock. Failure to retire key
envelopes never acknowledges key destruction or invokes teardown as though it
had succeeded. A later record for the same domain has a new random key and
generation even though its HMAC directory name can be the same.

Native site retirement for single deletion, delete-all and decay is
non-vetoable: CEF browsers are destroyed directly, not sent an ordinary
`CloseBrowser(true)` request that an embedder can refuse through `DoClose`.
Completion still waits for the original document/frame and worker identities
to disappear and for native cleanup/publication; scheduling a close is not
completion. Unrelated site browsers remain alive.

The window goes with the page. CEF closes the native window it created for a
retired browser. A CEF Views window belongs to the embedder and can hold other
browsers, so `DoClose` is still called there and decides only about the window:
return true to keep it. The page is destroyed either way. `profile_probe.py
--check windows` checks this against the X server.

Encryption does not hide record counts, ciphertext sizes or physical timestamps.
Someone without the key cannot identify domains by hashing guesses. A password
holder recovering SSD residual blocks may recover old traces; no secure-block
overwrite or profile-wide rekey is claimed, also not by a change of the password. Partial old chunk/map/record replay
does not match the current authenticated parent. Restoring a complete,
internally consistent old profile snapshot, including its authoritative root
and key envelopes, cannot be detected without an independent freshness anchor.
No TPM, remote service or monotonic keyring counter is introduced.

## Verification

Run only on the assigned, explicitly authorized build/test machine with its
disk-backed TMPDIR. `alloy_site_records_unittests` exercises the object, map,
chunked-file and coordinator layers, native namespace/locking contracts, key
clearing, concurrent handles, pending writes/deletion and post-publication
cleanup. It counts the objects a commit writes, compares the directory listing
with the reachable set after random operations, and reads a stored profile that
was written before objects were batched.
Multiprocess children deliberately `_exit` at every observed publication-fence
occurrence, including data/metadata writes/fsyncs, directory syncs, root
write/fsync/rename, and obsolete-object unlink/fsync. Record deletion additionally
exercises record-directory unlink and its parent-directory fsync. The nonfaulted
final child exits after the native success acknowledgement without cleanup, then
the parent observes the persisted result after reopen. These simulate process
crashes, not hardware power loss or a drive that lies about fsync. Others change the
password with data that waits, save something else right after it, and die at every fence
on the way; each time exactly one of the two passwords opens the profile.

Native SQLite/LevelDB/cache adapters and browser-store routing are separate
consumers of this mechanism; their own real-store round trips, tamper handling,
marker scans and both-config product gates are required when added.
