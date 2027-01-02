// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_SITE_RECORDS_AUTHENTICATED_OBJECTS_H_
#define BRAVE_ALLOY_SITE_RECORDS_AUTHENTICATED_OBJECTS_H_

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "base/containers/span.h"
#include "base/files/file.h"
#include "base/files/file_path.h"
#include "base/functional/function_ref.h"
#include "base/memory/raw_ptr.h"
#include "base/time/time.h"

namespace alloy::site_records {

// These errors survive translation into native VFS/Env/cache errors. In
// particular, kIntegrity must never be translated into "missing, create new".
enum class FileStatus {
  kOk,
  kNotFound,
  kExists,
  kInvalid,
  kDenied,
  kBusy,
  kIo,
  kIntegrity,
  kNotEmpty,
  kNotDirectory,
  kIsDirectory,
  // A root rename happened but the durability fence failed. The coordinator
  // must close admission until reopen; retrying with an old in-memory root
  // could overwrite an actually committed transaction.
  kCommitUncertain,
  // An asynchronous settings request lost its original admission before reply.
  kCancelled,
  // The disk is too full for this write. It was refused before it changed
  // anything: the profile stays open, and reading and deleting still work.
  kNoSpace,
  // The system had no file descriptor or memory left for reading. That says
  // nothing about the file, and nothing was changed. An unlock hands this out and
  // can be repeated. An open profile waits until there is one again.
  kTryAgain,
};

// Expected lifecycle/admission refusals are not storage failures. Keep their
// identity at native adapter boundaries; never infer this from a later fence.
constexpr bool IsAdmissionRefusal(FileStatus status) {
  return status == FileStatus::kDenied || status == FileStatus::kBusy ||
      status == FileStatus::kCancelled;
}

constexpr size_t kRecordChunkSize = 4096;
using ObjectId = std::array<uint8_t, 32>;
using ObjectPage = std::array<uint8_t, kRecordChunkSize>;

// Noncopyable key material. Moves wipe their source, replacement wipes its old
// value, and destruction uses the crypto provider's non-elidable cleansing.
class SecretKey {
 public:
  SecretKey();
  explicit SecretKey(base::span<const uint8_t, 32> bytes);
  SecretKey(SecretKey&& other) noexcept;
  SecretKey& operator=(SecretKey&& other) noexcept;
  SecretKey(const SecretKey&) = delete;
  SecretKey& operator=(const SecretKey&) = delete;
  ~SecretKey();
  base::span<const uint8_t, 32> bytes() const { return bytes_; }
  void Clear();

 private:
  ObjectId bytes_{};
};

void Cleanse(base::span<uint8_t> bytes);
// Whether a part of a page is all padding.
bool IsZero(base::span<const uint8_t> bytes);
FileStatus RandomId(ObjectId* id);
FileStatus RandomKey(SecretKey* key);
// Takes the same time wherever the two differ.
bool SameKey(const SecretKey& a, const SecretKey& b);
SecretKey DeriveKey(const SecretKey& key,
                    base::span<const uint8_t> salt,
                    base::span<const uint8_t> info);
ObjectId KeyedName(const SecretKey& key, base::span<const uint8_t> name);
ObjectId Digest(base::span<const uint8_t> bytes);
std::string ObjectName(const ObjectId& id);
FileStatus WrapKey(const SecretKey& wrapping_key,
                   const SecretKey& key,
                   base::span<const uint8_t> binding,
                   std::vector<uint8_t>* envelope);
FileStatus UnwrapKey(const SecretKey& wrapping_key,
                     base::span<const uint8_t> envelope,
                     base::span<const uint8_t> binding,
                     SecretKey* key);

// What the disk still takes from this user. Unset when it does not say.
struct DiskSpace {
  std::optional<uint64_t> bytes;
  std::optional<uint64_t> files;
};

// The most that |content_bytes| become as sealed objects, their map included.
uint64_t SealedContentBound(uint64_t content_bytes);
// The same for the new entry of one changed file, up to the catalogue.
uint64_t SealedEntryBound();

// Whether a store may write |write_bytes| more while |waiting_bytes| of sealed
// objects are promised to earlier work. A reserve stays free for what must work
// on a full disk: publishing accepted work, settings, and deleting a site to
// make room. Zero bytes asks for a name only. That may use half of the reserve,
// because SQLite creates an empty log just to read a database.
bool HasRoomToWrite(const DiskSpace& space,
                    uint64_t waiting_bytes,
                    uint64_t write_bytes);

// Whether |waiting_bytes| of sealed objects can be published, and the root once
// more after them. For work that may use the reserve, but must not begin and then
// fail for want of room.
bool HasRoomToPublishTwice(const DiskSpace& space, uint64_t waiting_bytes);

struct ObjectRef {
  ObjectId id{};
  ObjectId digest{};
  bool empty() const;
  friend bool operator==(const ObjectRef&, const ObjectRef&) = default;
};

// These numbers are part of format v1, independent of C++ enum order elsewhere.
enum class ObjectType : uint32_t {
  kData = 1,
  kChunkMap = 2,
  kNamespace = 3,
  kCatalogue = 4,
  kRoot = 5,
  kKeyEnvelope = 6,
};

enum class PublishFence {
  kObjectWritten,
  // Every object of one batch is written, none of them is known to be durable.
  kObjectBatchWritten,
  // Objects over the staging limit are durable, but no root names them yet.
  kEarlyObjectsWritten,
  // The cleanup walk has read the record's names and removed nothing yet.
  kRecordWalked,
  kObjectSynced,
  // Every object of every changed directory is durable, no directory is yet.
  kAllObjectsSynced,
  kObjectsDirectorySynced,
  // The directories are too. What names these objects is not written yet.
  kAllDirectoriesSynced,
  kRootWritten,
  kRootSynced,
  kRootRenamed,
  kRootDirectorySynced,
  kObsoleteObjectsUnlinked,
  kObsoleteDirectorySynced,
  kRecordDirectoryUnlinked,
  kRecordDirectorySynced,
  // The directory of a new profile was made and is not opened yet. Nothing is
  // written here, so this step cannot fail: the answer is ignored.
  kDirectoryMade,
  // A new profile has a directory, is complete, or is in its place.
  kProfileStarted,
  kProfileComplete,
  kProfileMoved,
  // What is left of an earlier creation is locked, and not looked at yet.
  kUnfinishedLocked,
};

// Whether a directory is too old to be the one that a mkdir() just made. |asked|
// was read before that call, |parent_changed| is what it left in the parent: a
// file server has a clock of its own, and both stand on the same one.
bool IsOlderThanItsCreation(base::Time born,
                            base::Time asked,
                            base::Time parent_changed);

// Used by fault-injection tests; the production default is empty. The path is
// an opaque physical object, never a native filename or domain. Runs on the
// serialized coordinator sequence, not from an untrusted store callback.
using FileFault =
    std::function<FileStatus(PublishFence, const base::FilePath&)>;

// What a failed read says about the object it was for. |error| is an errno, or
// zero for a file that ended early. An object that is gone, replaced or on a bad
// sector is lost, and only a system that is short of something is no answer.
FileStatus ReadFailure(int error);
// Stands in for the system in tests: the errno with which reading this object
// fails, or zero to read it.
using ReadFault = std::function<int(const base::FilePath&)>;

// One owning directory descriptor; relative operations never follow a symlink.
// The profile root is flock-locked for the entire coordinator lifetime. This
// rejects accidental second owners across processes AND within one process.
// Adapters share that coordinator, not a mutable process-global encryption key.
class ObjectDirectory {
 public:
  static FileStatus Open(const base::FilePath& path,
                         bool create,
                         bool exclusive_owner,
                         std::unique_ptr<ObjectDirectory>* out);
  ~ObjectDirectory();
  ObjectDirectory(const ObjectDirectory&) = delete;
  ObjectDirectory& operator=(const ObjectDirectory&) = delete;

  FileStatus Child(const ObjectId& name,
                   bool create,
                   std::unique_ptr<ObjectDirectory>* out);

  // Seals into memory. Sync() writes what is still wanted by then; only when
  // more than the staging limit waits are objects written before that, and no
  // root names those either until the next publication.
  // Every call allocates a fresh random 256-bit extent ID, even on retry.
  // Exactly one (extent key, chunk index) seal is allowed per physical object.
  // Binding is canonical coordinator-supplied profile/record/generation/
  // purpose/file identity. It must be identical at read, never read from disk.
  FileStatus Seal(ObjectType type,
                  const SecretKey& key,
                  base::span<const uint8_t> binding,
                  uint64_t index,
                  base::span<const uint8_t, kRecordChunkSize> plaintext,
                  ObjectRef* out);
  FileStatus Read(ObjectType type,
                  const SecretKey& key,
                  base::span<const uint8_t> binding,
                  uint64_t index,
                  const ObjectRef& ref,
                  ObjectPage* out) const;
  // Writes and flushes every staged object. If it fails, what was not written
  // stays staged and readable, and no partial file remains.
  FileStatus WriteStaged();
  // Makes every staged object durable, then the directory that names them.
  FileStatus Sync();
  // The same for many directories, one step at a time for all of them: every
  // object is durable before the first directory is flushed. Flushes that follow each other share the
  // filesystem's own commits, so many small changes cost little more than one.
  static FileStatus SyncAll(base::span<ObjectDirectory* const> directories);
  // No live state refers to this object any more. A staged one is dropped and
  // never reaches the disk. A written one may still belong to the published
  // root, so it stays until UnlinkObsolete() after the next publication.
  void Retire(const ObjectId& id);
  // Only call after a root that names none of the retired objects is durable.
  FileStatus UnlinkObsolete();
  static FileStatus UnlinkAllObsolete(
      base::span<ObjectDirectory* const> directories);
  // Lock, revocation and deletion: forget all unpublished work.
  void DropStaged();
  size_t staged_bytes() const { return staged_bytes_; }
  DiskSpace FreeSpace() const;
  void SetStagingLimitForTesting(size_t bytes) { staging_limit_ = bytes; }

  // The bootstrap contains ONLY public key-source parameters and the wrapped
  // random profile key. It is also AEAD-bound to the root. ReadBootstrap does
  // not authenticate; the caller must unwrap the key and ReadRoot before
  // trusting any contents. No private profile/site metadata goes here.
  FileStatus ReadBootstrap(std::vector<uint8_t>* out) const;
  FileStatus ReadRoot(const SecretKey& key,
                      ObjectPage* page,
                      std::vector<uint8_t>* bootstrap) const;
  // kCommitUncertain: the new root is in place, but might not survive a loss of
  // power. After any other failure the old one is, and no unfinished file stays.
  FileStatus PublishRoot(const SecretKey& key,
                         base::span<const uint8_t> bootstrap,
                         base::span<const uint8_t, kRecordChunkSize> page);

  // Only call on the catalogue-object directory after its new root is durable.
  // Key-bearing pages are individual unlinkable objects, never append-packed
  // alongside live pages. Failure prevents acknowledgement of key destruction.
  // Retired objects stay: the published root may name them until the next one.
  // |stop| ends a cleanup between two objects with kCancelled. A deletion that
  // is about to be acknowledged passes none.
  FileStatus Prune(const std::set<ObjectId>& live,
                   const std::atomic<bool>* stop = nullptr);
  // The profile root contains the authoritative "root", catalogue directory,
  // record directories and possibly unpublished opaque root envelopes. After
  // authenticating root, remove ONLY unreferenced owned opaque objects/dirs.
  // An unexpected name/type is an integrity error, never followed or ignored. With
  // |leave_strangers| one in the directory of a deleted record stays there, and so
  // does that directory: no key is left for it, and no site is concerned.
  FileStatus CleanupRoot(const std::set<ObjectId>& live_directories,
                         bool leave_strangers = false);
  FileStatus RemoveChild(const ObjectId& name);
  // Gives a directory that cannot be removed a name that no record has.
  FileStatus SetAside(const ObjectId& name);

  // A new profile is made beside its place and appears there only once it is
  // complete, whatever ends the process before. Refuses an existing |path|, and
  // with kDenied to publish anything else than the directory that was made.
  // |path| is beside its present place, in the directory that is held since.
  // kCommitUncertain: it is there, but might not survive a loss of power.
  FileStatus MoveTo(const base::FilePath& path);
  // Where the profile for |path| is made. Such names are for this alone, so
  // nothing with one is ever a profile that somebody has completed.
  static base::FilePath UnfinishedPlace(const base::FilePath& path);
  static bool IsUnfinishedPlace(const base::FilePath& path);
  // A child follows its parent.
  void MovedInto(const ObjectDirectory& parent) {
    path_ = parent.path_.Append(path_.BaseName());
  }
  // Removes what an ended process left of a profile it was making. kBusy while
  // another one still does. Anything that no profile holds stays and is
  // reported. |path| is an UnfinishedPlace().
  static FileStatus RemoveUnfinished(const base::FilePath& path);
  // The same for one that this process holds, after a failure. Removes nothing
  // unless it is still in its place.
  FileStatus RemoveUnfinished();

  void SetFaultForTesting(FileFault fault);
  // Also for the children that are opened from now on.
  void SetReadFaultForTesting(ReadFault fault) { read_fault_ = std::move(fault); }
  // Reads wait for a file descriptor from now on, also those of children that are
  // opened later. Once |hurry| is true they give up with kTryAgain. It has to
  // outlive this directory.
  void WaitForDescriptorsUntil(const std::atomic<bool>* hurry) { hurry_ = hurry; }
  // Also for what no caller can reach yet: directories opened from now on.
  static void SetFaultOfNewDirectoriesForTesting(FileFault fault);
  // Counts every step of every publication, for this directory and its children.
  // Whoever waits for a slow disk can tell that it still works.
  std::shared_ptr<const std::atomic<uint64_t>> steps() const { return steps_; }
  const base::FilePath& path() const { return path_; }

 private:
  ObjectDirectory(base::FilePath path, base::File directory);
  static FileFault& FaultOfNewDirectories();
  // Whether the name of an unfinished profile still is this directory: kDenied
  // if it is another one, kNotFound if there is none.
  FileStatus CheckInPlace() const;
  // Whether everything in here can be from a creation that did not end.
  FileStatus CheckUnfinished() const;
  FileStatus Fault(PublishFence fence, const base::FilePath& path) const;
  std::shared_ptr<std::atomic<uint64_t>> steps_ =
      std::make_shared<std::atomic<uint64_t>>(0);
  // Repeats |read| for as long as the system is short of something.
  FileStatus Patiently(base::FunctionRef<FileStatus()> read) const;
  FileStatus ReadPhysical(const std::string& name,
                          size_t maximum,
                          std::vector<uint8_t>* out) const;
  FileStatus TryReadPhysical(const std::string& name,
                             size_t maximum,
                             std::vector<uint8_t>* out) const;
  struct StagedObject {
    uint64_t sequence = 0;
    std::vector<uint8_t> ciphertext;
  };
  void Unstage(std::map<ObjectId, StagedObject>::iterator object);
  struct BatchObject {
    raw_ptr<ObjectDirectory> directory;
    ObjectId id;
    base::File file;
    // The file exists. It is closed as soon as it is durable.
    bool created = false;
  };
  static FileStatus WriteAllStaged(
      base::span<ObjectDirectory* const> directories);
  static FileStatus WriteBatch(base::span<BatchObject> batch);
  // |no_descriptor| tells that nothing was done for want of one.
  FileStatus CreateStaged(BatchObject& object, bool* no_descriptor);

  static constexpr size_t kStagingLimit = 8 * 1024 * 1024;
  base::FilePath path_;
  base::File directory_;
  // Where an unfinished profile is, until it is in its place.
  base::File parent_;
  FileFault fault_;
  ReadFault read_fault_;
  raw_ptr<const std::atomic<bool>> hurry_ = nullptr;
  // Ciphertext only, in creation order: children before the pages naming them.
  std::map<ObjectId, StagedObject> staged_;
  std::map<uint64_t, ObjectId> staged_order_;
  uint64_t next_sequence_ = 0;
  size_t staged_bytes_ = 0;
  size_t staging_limit_ = kStagingLimit;
  std::set<ObjectId> obsolete_;
  // Files a failed batch made and could not remove again.
  std::set<ObjectId> torn_;
};

// The objects of one copy-on-write update. Until Accept() the old root is the
// live one, so what the update replaces has to stay and what it made has to go
// if it fails. After any failed step the update must be abandoned.
class ObjectUpdate {
 public:
  explicit ObjectUpdate(ObjectDirectory& directory);
  ~ObjectUpdate();
  ObjectUpdate(const ObjectUpdate&) = delete;
  ObjectUpdate& operator=(const ObjectUpdate&) = delete;

  void Created(const ObjectRef& ref);
  // An object this update made itself goes at once: nothing else can name it.
  void Replaced(const ObjectRef& ref);
  // The new root is the live one from here on.
  void Accept();
  // The new root is part of |outer|, which decides over these objects too.
  void AcceptInto(ObjectUpdate& outer);

 private:
  ObjectDirectory& directory_;
  std::set<ObjectId> created_;
  std::vector<ObjectId> replaced_;
};

}  // namespace alloy::site_records

#endif  // BRAVE_ALLOY_SITE_RECORDS_AUTHENTICATED_OBJECTS_H_
