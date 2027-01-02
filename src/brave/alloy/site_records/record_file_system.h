// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_SITE_RECORDS_RECORD_FILE_SYSTEM_H_
#define BRAVE_ALLOY_SITE_RECORDS_RECORD_FILE_SYSTEM_H_

#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "base/functional/function_ref.h"
#include "brave/alloy/site_records/encrypted_file_contents.h"

class GURL;

namespace alloy::site_records {

// Whether this file only holds what the engine can make again from other files: the
// compiled filter lists. Damage in the content of such a file closes nothing. Its reads
// answer kIntegrity, and whoever owns it removes it and makes it again.
bool IsDerivedFile(StorePurpose purpose, std::string_view path);

struct RecordInfo {
  base::UnguessableToken id;
  base::UnguessableToken generation;
  ObjectId directory{};
  std::string domain;
  int64_t created_us = 0;
  int64_t last_visit_us = 0;
  std::vector<uint8_t> metadata;
  // Damage in the files of one site closes its record until the next unlock, and no
  // other. It stays listed. Its files and its catalogue entry are left as they are,
  // so a file that is put back heals it. Only a deletion removes it.
  bool damaged = false;
};

struct RecordFileInfo {
  ObjectId identity{};
  uint64_t length = 0;
  int64_t modified_us = 0;
  bool directory = false;
};

struct RecordDirectoryEntry {
  std::string name;
  RecordFileInfo info;
};

// Borrowed bytes for a complete native settings-file replacement. The caller
// retains them only for the synchronous transaction. No plaintext staging FD
// or independently persisted cross-record dependency index is involved.
struct SettingsReplacement {
  RecordCapability capability;
  StorePurpose purpose;
  std::string name;
  base::span<const uint8_t> bytes;
};

enum class RecordOpen { kOpen, kOpenOrCreate, kCreate, kCreateOrTruncate };
enum class RecordDeletion { kDeleted, kDeletedFilesPending };
enum class RecordFileLock { kNone, kShared, kReserved, kPending, kExclusive };

// One round of background cleanup over the records that need it.
struct LeftoverRound {
  // Records whose walk failed for now. The round goes on without them.
  std::set<base::UnguessableToken> failed;
  bool more = true;
};

class RecordFile;
struct RecordFileState;

// The only persistence owner. All native adapters share this coordinator and
// use capability-bound virtual names; none receives a native ciphertext FD or
// a raw key. Its mutex covers admission, file revisions, namespace/catalogue
// publication and generation revocation. Different processes cannot share an
// unlocked profile: its directory inode is locked for this owner's lifetime.
class RecordFileSystem : public std::enable_shared_from_this<RecordFileSystem> {
 public:
  static FileStatus Create(const base::FilePath& path,
                           SecretKey profile_key,
                           std::vector<uint8_t> public_bootstrap,
                           std::shared_ptr<RecordFileSystem>* out);
  static FileStatus Open(const base::FilePath& path,
                         SecretKey profile_key,
                         std::shared_ptr<RecordFileSystem>* out);
  static FileStatus ReadBootstrap(const base::FilePath& path,
                                  std::vector<uint8_t>* out);
  ~RecordFileSystem();
  RecordFileSystem(const RecordFileSystem&) = delete;
  RecordFileSystem& operator=(const RecordFileSystem&) = delete;

  // Explicit lock first flushes completed logical writes, then revokes and
  // wipes even if flushing fails. The error is returned to the lifecycle owner;
  // failure is never reported as a successful durable close. Destructor is an
  // emergency wipe, not a substitute for handling native Close/Sync errors.
  FileStatus Lock();
  // unlocked(), failure(), SetFailureObserver(), profile_id() and
  // ProfileCapability() never wait for the disk: the main thread asks them while
  // others write.
  bool unlocked() const;
  // Goes up with every step of what is written to the disk. Never waits.
  uint64_t written_steps() const;
  // The damage or I/O error that closed the files, also after a later Lock(). kOk
  // while they are open and after a lock without an error. A call for one site can
  // answer kIntegrity while this is kOk: then that site's record is closed.
  FileStatus failure() const;
  // Runs once with that error, at once if it has happened already. Whoever finds
  // damage may have nobody to tell: a background cleanup, or an open store that only
  // sees refusals afterwards. It is called under the commit barrier: it must only
  // signal, never call back.
  void SetFailureObserver(std::function<void(FileStatus)> observer);
  // Runs once for each site whose record is closed for damage, at once for those that
  // are already. The same rules as for the failure observer.
  using DamageObserver = std::function<void(const std::string& domain)>;
  void SetDamageObserver(DamageObserver observer);
  // For damage that only a store can see, because the files could be read and hold
  // something else than they should. An unknown |record| is one that was deleted.
  void ReportDamage(base::UnguessableToken record);
  // A publication error preserves its status, closes admission and wipes keys;
  // only reopening the authenticated authoritative root can resume operation.
  // Clearing a transient fault cannot publish a previously refused mutation.
  // Callers that wait at the same time share one publication.
  FileStatus Sync();
  // A killed process can leave ciphertext that no root names. It goes at the
  // first store open of its record. For records nobody opens, call this in the
  // background while |round->more|: each call looks at one record and
  // authenticates everything it keeps. Lock() does not wait for it to finish.
  // A record that fails without damage is left out for the rest of the round.
  FileStatus CollectLeftovers(LeftoverRound* round);
  // Runs when a record needs that cleanup again after its last walk. It is
  // called under the commit barrier: it must only signal, never call back.
  void SetLeftoverObserver(std::function<void()> observer);
  base::UnguessableToken profile_id() const;
  std::vector<uint8_t> bootstrap() const;
  // Both callbacks below run under the commit barrier, so they must not derive a key
  // from a password or do anything else that takes long. The profile key stays behind
  // it: a lock that is acknowledged has wiped the only copy.
  //
  // Sets |matches| to whether |unwrap| gets the key of this profile out of its
  // bootstrap. kDenied: the files are locked. Changes nothing.
  using UnwrapBootstrap = base::FunctionRef<FileStatus(
      base::span<const uint8_t> bootstrap, SecretKey* profile_key)>;
  FileStatus CheckBootstrapKey(UnwrapBootstrap unwrap, bool* matches);
  // Publishes what waits, and then the root once more with the bootstrap that |wrap|
  // makes. Later publications write that one too.
  //
  // kDenied: a lock came first, or |admitted| says that one is on its way. Nothing was
  // written. kCommitUncertain: the new bootstrap is in place, but might not survive a
  // loss of power. The files are closed. Anything else: the old one is in place. The
  // files are open and unchanged, unless what waited could not be published.
  using WrapBootstrap = base::FunctionRef<FileStatus(
      const SecretKey& profile_key, std::vector<uint8_t>* bootstrap)>;
  FileStatus ReplaceBootstrap(base::FunctionRef<bool()> admitted, WrapBootstrap wrap);

  // Browser-owned principal only; R16 grouping never changes origin/StorageKey
  // security checks inside the selected shard. Domains and private metadata
  // are encrypted, and record names are full profile-keyed HMAC-SHA-256 values.
  FileStatus ResolveRecord(const GURL& browser_owned_url,
                            const url::Origin& browser_owned_origin,
                            bool create,
                            RecordInfo* out);
  FileStatus ListRecords(std::vector<RecordInfo>* out);
  // The lengths of all files in the record, as their stores see them.
  FileStatus RecordSize(base::UnguessableToken id, uint64_t* bytes);
  // Hold a profile-generation fence across whole-catalogue live retirement.
  // Ordinary site creation/writes return kBusy; reads and profile-private files
  // remain admitted. Only key/reference retirement may write through the fence.
  FileStatus BeginSiteDeletion(base::UnguessableToken* fence);
  // Lift only this fence, after the live site set and native retirement are empty.
  FileStatus EndSiteDeletion(base::UnguessableToken fence);
  // Non-mutating, authoritative admission for native adapters, including current
  // fences. Capability lifetime alone does not imply writable backend access.
  FileStatus CheckAccess(const RecordCapability& capability, StorePurpose purpose,
                         StorageAccess access);
  FileStatus SetRecordMetadata(base::UnguessableToken record,
                                base::span<const uint8_t> metadata);
  // Only a browser-owned committed top-level document calls this. Reads,
  // embedded frames, workers and background writes never refresh the clock.
  FileStatus RecordVisit(base::UnguessableToken record, int64_t now_us);
  FileStatus ClampFutureRecordTimes(int64_t now_us);
  RecordCapability Capability(base::UnguessableToken record,
                               StorePurpose purpose);
  // A separate profile-private tree uses profile-derived keys. It is not a
  // site record, never appears in ListRecords and cannot be site-deleted.
  RecordCapability ProfileCapability(StorePurpose purpose);
  FileStatus RecordKeyEnvelopePathForTesting(base::UnguessableToken record,
                                             base::FilePath* out);

  // R13: publish key/root removal and unlink superseded key envelopes first,
  // revoke/wipe every handle, then invoke engine teardown outside the mutex,
  // then remove data objects. No teardown callback precedes key destruction.
  // Admission for the same record directory stays closed through teardown.
  FileStatus DeleteRecord(base::UnguessableToken record,
                            std::function<void()> teardown,
                            RecordDeletion* result);

  // Native preferences and their R5 generated references commit through the
  // same catalogue publication. Each replacement is settings-purpose scoped,
  // <=64 MiB and fully authenticated before replacement. Existing open handles
  // remain detached native snapshots; they cannot restore a replaced name.
  FileStatus ReplaceSettings(base::span<const SettingsReplacement> replacements);
  FileStatus DeleteRecordWithSettings(
      base::UnguessableToken record,
      base::span<const SettingsReplacement> replacements,
      std::function<void()> teardown,
      RecordDeletion* result);
  // Split the same R13 transaction around asynchronous live teardown. The
  // opaque ticket keeps directory admission closed until FinishRecordDeletion;
  // no worker waits for UI and no caller can re-open the retired generation.
  FileStatus RetireRecordWithSettings(base::UnguessableToken record,
      base::span<const SettingsReplacement> replacements, base::UnguessableToken* ticket,
      std::optional<int64_t> unchanged_visit = std::nullopt);
  // The same for a site that has no record: it gets none until FinishRecordDeletion, so
  // that what native owners hold of it can go meanwhile. kExists if it has one.
  FileStatus RetireSiteWithoutRecord(const GURL& browser_owned_url,
      const url::Origin& browser_owned_origin,
      base::span<const SettingsReplacement> replacements, base::UnguessableToken* ticket);
  FileStatus FinishRecordDeletion(base::UnguessableToken ticket, RecordDeletion* result);

  FileStatus OpenFile(const RecordCapability& capability,
                      StorePurpose purpose,
                      std::string_view relative_name,
                      RecordOpen mode,
                      std::shared_ptr<RecordFile>* out);
  FileStatus Stat(const RecordCapability& capability,
                  StorePurpose purpose,
                  std::string_view relative_name,
                  RecordFileInfo* out);
  FileStatus List(const RecordCapability& capability,
                  StorePurpose purpose,
                  std::string_view relative_directory,
                  std::vector<RecordDirectoryEntry>* out);
  FileStatus CreateDirectory(const RecordCapability& capability,
                             StorePurpose purpose,
                             std::string_view relative_name,
                             bool recursive = false);
  FileStatus Remove(const RecordCapability& capability,
                    StorePurpose purpose,
                    std::string_view relative_name,
                    bool recursive = false);
  FileStatus Rename(const RecordCapability& capability,
                    StorePurpose purpose,
                    std::string_view from,
                    std::string_view to);

  void SetFaultForTesting(FileFault fault);
  // Runs behind the barrier, for every object that is read from the disk.
  void SetReadFaultForTesting(ReadFault fault);
  // Stands in for what the filesystem reports.
  void SetFreeSpaceForTesting(std::function<DiskSpace()> space);
  // Zero writes every sealed object at once.
  void SetStagingLimitForTesting(size_t bytes);
  size_t StagedBytesForTesting() const;
  // How many threads wait for the commit barrier, and how many got it after its
  // present holder had asked for it.
  size_t WaitingForTesting() const;
  uint64_t OvertakenForTesting() const;
  // True once a Lock() waits for, or has, the commit barrier.
  bool LockRequestedForTesting() const;
  // Observes that coordinator-owned key buffers and live file helpers were
  // actually cleared after Lock, rather than merely checking a lock flag.
  bool KeysClearedForTesting() const;

 private:
  friend class RecordFile;
  struct Impl;
  explicit RecordFileSystem(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
  // Of the profile's own record, for as long as the files are open.
  const std::shared_ptr<const RecordCapabilityIssuer> profile_issuer_;
  const std::shared_ptr<const std::atomic<uint64_t>> steps_;
};

// What a write asks of a disk that is nearly full.
enum class RecordRoom {
  // New data, refused before it would touch the reserve.
  kAsk,
  // Undoes accepted work, or ends it. HoldRoom() kept this room free, and a
  // refusal would leave the store broken instead of unchanged.
  kHeld,
};

// A handle shares file identity and current logical revision with other handles
// in the coordinator. Rename preserves identity; unlink/replace detaches the
// name while keeping old handles usable until close or generation revocation.
// The weak owner cannot keep profile keys alive after lifecycle-owner teardown.
class RecordFile {
 public:
  ~RecordFile();
  RecordFile(const RecordFile&) = delete;
  RecordFile& operator=(const RecordFile&) = delete;
  FileStatus Read(uint64_t offset, base::span<uint8_t> bytes, size_t* read);
  FileStatus Write(uint64_t offset,
                   base::span<const uint8_t> bytes,
                   RecordRoom room = RecordRoom::kAsk);
  // This file can undo |bytes| of changes to others. Until the last handle
  // closes or the number changes, every store leaves the room to do so.
  void HoldRoom(uint64_t bytes);
  // Bounded coordinator-owned append buffering; all file operations observe
  // pending bytes and lock/revoke wipes them together with the file keys. A
  // refused append takes nothing.
  FileStatus AppendBuffered(base::span<const uint8_t> bytes);
  FileStatus FlushBuffered();
  FileStatus SetLength(uint64_t length);
  FileStatus GetInfo(RecordFileInfo* out);
  FileStatus Sync();
  FileStatus Close();
  FileStatus Lock(RecordFileLock lock);
  FileStatus Unlock(RecordFileLock lock = RecordFileLock::kNone);
  FileStatus HasReservedLock(bool* out);
  FileStatus GetLock(RecordFileLock* out);
  bool KeysClearedForTesting() const;

 private:
  friend class RecordFileSystem;
  friend struct RecordFileSystem::Impl;
  RecordFile(std::weak_ptr<RecordFileSystem> owner,
              RecordCapability capability,
              StorePurpose purpose,
              std::shared_ptr<RecordFileState> state);
  std::weak_ptr<RecordFileSystem> owner_;
  RecordCapability capability_;
  const StorePurpose purpose_;
  std::shared_ptr<RecordFileState> state_;
  bool closed_ = false;
};

}  // namespace alloy::site_records

#endif  // BRAVE_ALLOY_SITE_RECORDS_RECORD_FILE_SYSTEM_H_
