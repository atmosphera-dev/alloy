// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/site_records/record_file_system.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <set>
#include <tuple>
#include <utility>

#include "base/files/file_util.h"
#include "brave/alloy/site_records/commit_barrier.h"
#include "brave/alloy/site_records/encrypted_tree.h"
#include "url/gurl.h"

namespace alloy::site_records {
namespace {

constexpr uint64_t kMaxPublications = (uint64_t{1} << 32) - 1;
constexpr size_t kMaxRecordMetadata = 2048;

int64_t NowMicros() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::system_clock::now().time_since_epoch()).count();
}

void WipeString(std::string* text) {
  Cleanse(base::as_writable_byte_span(*text));
  text->clear();
}

struct Encoder {
  std::vector<uint8_t> bytes;
  ~Encoder() { Cleanse(bytes); }
  void U32(uint32_t value) {
    for (int shift : {24, 16, 8, 0}) {
      bytes.push_back(value >> shift);
    }
  }
  void U64(uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) {
      bytes.push_back(value >> shift);
    }
  }
  void Raw(base::span<const uint8_t> value) {
    bytes.insert(bytes.end(), value.begin(), value.end());
  }
  void Blob(base::span<const uint8_t> value) {
    U32(value.size());
    Raw(value);
  }
  void Text(std::string_view text) { Blob(base::as_byte_span(text)); }
  void Token(base::UnguessableToken token) {
    U64(token.GetHighForSerialization());
    U64(token.GetLowForSerialization());
  }
  void Ref(const ObjectRef& ref) {
    Raw(ref.id);
    Raw(ref.digest);
  }
  void FileRoot(const FileContentsRoot& root) {
    Raw(root.file_id);
    U64(root.length);
    U64(root.revision);
    Ref(root.chunks);
  }
};

struct Decoder {
  explicit Decoder(base::span<const uint8_t> input) : remaining(input) {}
  base::span<const uint8_t> remaining;
  bool valid = true;
  base::span<const uint8_t> Take(size_t size) {
    if (remaining.size() < size) {
      valid = false;
      return {};
    }
    const auto result = remaining.first(size);
    remaining = remaining.subspan(size);
    return result;
  }
  uint32_t U32() {
    uint32_t result = 0;
    for (uint8_t b : Take(4)) {
      result = (result << 8) | b;
    }
    return result;
  }
  uint64_t U64() {
    uint64_t result = 0;
    for (uint8_t b : Take(8)) {
      result = (result << 8) | b;
    }
    return result;
  }
  ObjectId Id() {
    ObjectId id{};
    const auto bytes = Take(32);
    if (valid) {
      base::span(id).copy_from(bytes);
    }
    return id;
  }
  base::span<const uint8_t> Blob(size_t maximum) {
    const auto length = U32();
    if (length > maximum) {
      valid = false;
      return {};
    }
    return Take(length);
  }
  std::string Text(size_t maximum) {
    const auto bytes = Blob(maximum);
    return std::string(bytes.begin(), bytes.end());
  }
  base::UnguessableToken Token() {
    const auto high = U64();
    const auto low = U64();
    auto token = base::UnguessableToken::Deserialize(high, low);
    valid &= token.has_value();
    return token.value_or(base::UnguessableToken());
  }
  ObjectRef Ref() {
    ObjectRef ref;
    ref.id = Id();
    ref.digest = Id();
    valid &= (ref.id == ObjectId{}) == (ref.digest == ObjectId{});
    return ref;
  }
  FileContentsRoot FileRoot() {
    FileContentsRoot root;
    root.file_id = Id();
    root.length = U64();
    root.revision = U64();
    root.chunks = Ref();
    valid &= root.file_id != ObjectId{} &&
             root.length <= EncryptedFileContents::kMaxLength &&
             root.revision <= EncryptedFileContents::kMaxRevision;
    return root;
  }
  bool Done() const { return valid && remaining.empty(); }
};

struct WipedBytes {
  std::vector<uint8_t> bytes;
  ~WipedBytes() { Cleanse(bytes); }
};

struct WipedPage {
  ObjectPage page{};
  ~WipedPage() { Cleanse(page); }
};

struct NamespaceEntry {
  uint32_t purpose = 0;
  ObjectId parent{};
  std::string name;
  bool directory = false;
  int64_t modified_us = 0;
  FileContentsRoot root;
  ~NamespaceEntry() { WipeString(&name); }
};

bool ValidComponent(std::string_view name) {
  return !name.empty() && name.size() <= 255 && name != "." && name != ".." &&
         name.find('/') == std::string_view::npos &&
         name.find('\0') == std::string_view::npos;
}

FileStatus Components(std::string_view name, std::vector<std::string>* out) {
  if (name.empty() || name == ".") {
    return FileStatus::kOk;
  }
  if (name.size() > 4096) {
    return FileStatus::kInvalid;
  }
  while (!name.empty()) {
    const auto slash = name.find('/');
    const auto part = name.substr(0, slash);
    if (!ValidComponent(part)) {
      return FileStatus::kInvalid;
    }
    out->emplace_back(part);
    if (slash == std::string_view::npos) {
      return FileStatus::kOk;
    }
    name.remove_prefix(slash + 1);
    if (name.empty()) {
      return FileStatus::kInvalid;
    }
  }
  return FileStatus::kOk;
}

RecordFileInfo EntryInfo(const NamespaceEntry& entry) {
  return {entry.root.file_id, entry.root.length, entry.modified_us,
          entry.directory};
}

StorePurpose PurposeForTag(uint32_t tag) {
  constexpr auto purposes = std::to_array<StorePurpose>({
      StorePurpose::kCookies, StorePurpose::kDomStorage,
      StorePurpose::kIndexedDb, StorePurpose::kCacheStorage,
      StorePurpose::kFileSystem, StorePurpose::kServiceWorkers,
      StorePurpose::kBackgroundJobs, StorePurpose::kHttpCache,
      StorePurpose::kCodeCache, StorePurpose::kHistory,
      StorePurpose::kVisitedLinks, StorePurpose::kFavicons,
      StorePurpose::kSiteSettings, StorePurpose::kQuota,
      StorePurpose::kTransportSecurity, StorePurpose::kServerProperties,
      StorePurpose::kReportingConfiguration, StorePurpose::kSharedDictionaries,
      StorePurpose::kMediaDeviceSalts, StorePurpose::kOriginTrials,
      StorePurpose::kNotifications, StorePurpose::kBlobSpill,
      StorePurpose::kProfileSettings, StorePurpose::kProfileCertificates,
      StorePurpose::kProfileCustomFilters, StorePurpose::kProfileDictionary,
      StorePurpose::kProfileAssets});
  // DecodeEntry rejects tags outside 1..27 before this internal call.
  return base::span(purposes)[tag - 1];
}

FileStatus DecodeEntry(base::span<const uint8_t> bytes, NamespaceEntry* entry) {
  Decoder in(bytes);
  if (in.U32() != 1) {
    return FileStatus::kIntegrity;
  }
  entry->purpose = in.U32();
  entry->parent = in.Id();
  entry->name = in.Text(255);
  const auto type = in.U32();
  entry->directory = type == 1;
  entry->modified_us = static_cast<int64_t>(in.U64());
  entry->root = in.FileRoot();
  if (!in.Done() || type > 1 || entry->purpose < 1 || entry->purpose > 27 ||
      !ValidComponent(entry->name) ||
      (entry->directory && (entry->root.length != 0 ||
                            entry->root.revision != 0 ||
                            !entry->root.chunks.empty()))) {
    return FileStatus::kIntegrity;
  }
  return FileStatus::kOk;
}

std::vector<uint8_t> RecordBinding(base::UnguessableToken profile,
                                   const RecordInfo& record) {
  Encoder out;
  out.Token(profile);
  out.Token(record.id);
  out.Token(record.generation);
  out.Raw(record.directory);
  return std::move(out.bytes);
}

}  // namespace

struct RecordFileState {
  NamespaceEntry entry;
  std::unique_ptr<EncryptedFileContents> contents;
  std::vector<uint8_t> pending_append;
  ~RecordFileState() { Cleanse(pending_append); }
  bool linked = true;
  bool dirty = false;
  // Changes elsewhere that this file can undo. See RecordFile::HoldRoom().
  std::atomic<uint64_t> held_bytes{0};
  size_t handles = 0;
  std::map<const RecordFile*, RecordFileLock> locks;
};

// The barrier for one call of a store on its files. Calls of cookie databases go to
// the front of the line: pages wait for cookies on every request, a deletion and a
// lock wait for them to be saved, and a transaction is dozens of small calls. They
// rarely publish, so they take little time from the others, and whoever waits gets in
// between two of them.
class StoreCall {
 public:
  StoreCall(CommitBarrier& barrier, StorePurpose purpose) : barrier_(barrier) {
    if (purpose == StorePurpose::kCookies) {
      barrier_.urgent().lock();
    } else {
      barrier_.lock();
    }
  }
  StoreCall(const StoreCall&) = delete;
  StoreCall& operator=(const StoreCall&) = delete;
  ~StoreCall() { barrier_.unlock(); }

 private:
  CommitBarrier& barrier_;
};

struct RecordFileSystem::Impl {
  struct Record {
    RecordInfo info;
    bool profile_private = false;
    SecretKey key;
    SecretKey namespace_key;
    SecretKey naming_key;
    std::vector<uint8_t> binding;
    std::vector<uint8_t> wrapped_key;
    std::shared_ptr<RecordCapabilityIssuer> issuer;
    std::unique_ptr<ObjectDirectory> objects;
    ObjectRef names;
    bool dirty = false;
    // Objects may be on disk that no list knows: after a crash, or because a
    // removed file's map could not be read. Cleared by a full walk.
    bool leftovers = false;
    std::map<ObjectId, std::shared_ptr<RecordFileState>> files;

    ~Record() { Wipe(); }
    void Wipe() {
      WipeContent();
      WipeString(&info.domain);
      Cleanse(info.metadata);
      info.metadata.clear();
    }
    // Everything but what the catalogue says about it.
    void WipeContent() {
      if (issuer) {
        issuer->Revoke();
      }
      if (objects) {
        objects->DropStaged();
      }
      key.Clear();
      namespace_key.Clear();
      naming_key.Clear();
      for (auto& [id, file] : files) {
        Cleanse(file->pending_append);
        file->pending_append.clear();
        file->contents->Revoke();
        WipeString(&file->entry.name);
        file->locks.clear();
      }
    }
  };

  explicit Impl(SecretKey key) : profile_key(std::move(key)) {}
  // The commit barrier. Every read, change and publication happens behind it.
  mutable CommitBarrier mutex;
  // The last publication of this process contains what these holders did.
  std::optional<uint64_t> published_through;
  // Written behind the barrier. The main thread asks for them at any time and
  // must not wait for what is being written to the disk.
  std::atomic<bool> open{true};
  std::atomic<FileStatus> failure{FileStatus::kOk};
  SecretKey profile_key;
  SecretKey lookup_key;
  SecretKey catalogue_key;
  SecretKey wrapping_key;
  base::UnguessableToken profile;
  ObjectId catalogue_directory{};
  uint64_t revision = 0;
  ObjectRef catalogue;
  std::vector<uint8_t> public_bootstrap;
  std::unique_ptr<ObjectDirectory> root;
  std::unique_ptr<ObjectDirectory> catalogue_objects;
  std::map<base::UnguessableToken, std::unique_ptr<Record>> records;
  base::UnguessableToken private_record;
  std::set<ObjectId> deleting;
  std::map<base::UnguessableToken, ObjectId> pending_deletions;
  base::UnguessableToken site_deletion_fence;
  // Set before Lock() waits for the mutex, so a running cleanup gives way.
  std::atomic<bool> locking{false};
  std::function<void()> leftover_observer;
  // Never held while anything is written.
  std::mutex failure_mutex;
  std::function<void(FileStatus)> failure_observer;
  // Behind the barrier.
  DamageObserver damage_observer;
  FileFault fault;
  std::optional<size_t> staging_limit;
  std::function<DiskSpace()> free_space;

  FileStatus Admission() const {
    return !open ? FileStatus::kDenied : failure.load();
  }

  void WipeKeys() {
    for (auto& [id, record] : records) {
      record->Wipe();
    }
    if (catalogue_objects) {
      catalogue_objects->DropStaged();
    }
    profile_key.Clear();
    lookup_key.Clear();
    catalogue_key.Clear();
    wrapping_key.Clear();
  }

  // Every damage or I/O error that closes the files comes through here. The first
  // one is the reason, what fails afterwards only follows from it.
  void CloseWith(FileStatus status) {
    WipeKeys();
    if (failure != FileStatus::kOk) return;
    std::function<void(FileStatus)> observer;
    {
      std::lock_guard lock(failure_mutex);
      failure = status;
      observer = std::exchange(failure_observer, nullptr);
    }
    if (observer) observer(status);
  }

  // Damage in the files of one site ends here. The profile's own record belongs to all
  // sites, so its damage is that of the profile.
  void CloseRecord(Record& record) {
    if (record.info.damaged) return;
    if (record.profile_private) {
      CloseWith(FileStatus::kIntegrity);
      return;
    }
    record.info.damaged = true;
    // Never written again: the catalogue keeps the entry that was published last.
    record.dirty = false;
    record.leftovers = false;
    record.WipeContent();
    if (damage_observer) damage_observer(record.info.domain);
  }

  // |record| is the one that was worked on, if there was one. What a caller hears of
  // it: nothing of a record that was closed meanwhile has been saved.
  FileStatus Observe(FileStatus status, Record* record = nullptr) {
    // Reads wait for a descriptor, and only a lock ends that. It is on its way.
    if (status == FileStatus::kTryAgain) {
      return FileStatus::kDenied;
    }
    if (status == FileStatus::kOk && record && record->info.damaged) {
      return FileStatus::kIntegrity;
    }
    if (status == FileStatus::kIntegrity && record && failure == FileStatus::kOk) {
      CloseRecord(*record);
    } else if (status == FileStatus::kIntegrity ||
               status == FileStatus::kCommitUncertain) {
      CloseWith(status);
    }
    return status;
  }

  void InitializeKeys() {
    Encoder salt;
    salt.Token(profile);
    lookup_key = DeriveKey(profile_key, salt.bytes,
        base::as_byte_span(std::string_view("alloy-directory-hmac-v1")));
    catalogue_key = DeriveKey(profile_key, salt.bytes,
        base::as_byte_span(std::string_view("alloy-catalogue-v1")));
    wrapping_key = DeriveKey(profile_key, salt.bytes,
        base::as_byte_span(std::string_view("alloy-record-wrapping-v1")));
    catalogue_directory = KeyedName(lookup_key,
        base::as_byte_span(std::string_view("\0alloy-profile-private-v1", 25)));
  }

  std::vector<uint8_t> CatalogueBinding() const {
    Encoder out;
    out.Token(profile);
    return std::move(out.bytes);
  }

  EncryptedTree CatalogueTree() {
    return EncryptedTree(*catalogue_objects, ObjectType::kCatalogue,
                           catalogue_key, CatalogueBinding());
  }

  EncryptedTree Names(Record& record) {
    return EncryptedTree(*record.objects, ObjectType::kNamespace,
                           record.namespace_key, record.binding);
  }

  ObjectId NameKey(Record& record, uint32_t purpose, const ObjectId& parent,
                   std::string_view name) const {
    Encoder out;
    out.U32(purpose);
    out.Raw(parent);
    out.Text(name);
    return KeyedName(record.naming_key, out.bytes);
  }

  void InitializeRecordKeys(Record& record) {
    record.binding = RecordBinding(profile, record.info);
    record.namespace_key = DeriveKey(record.key, record.binding,
        base::as_byte_span(std::string_view("alloy-namespace-v1")));
    record.naming_key = DeriveKey(record.key, record.binding,
        base::as_byte_span(std::string_view("alloy-native-naming-v1")));
    record.issuer = std::make_shared<RecordCapabilityIssuer>(
        profile, record.info.id, record.info.generation, StorageMode::kEncrypted);
  }

  // Of all records. A damaged one may have none.
  void ForEachDirectory(base::FunctionRef<void(ObjectDirectory&)> visit) const {
    for (const auto& [id, record] : records) {
      if (record->objects) visit(*record->objects);
    }
  }

  ObjectId PrivateDirectory() const {
    Encoder out;
    out.U32(0);  // Cannot be a canonical host/domain.
    out.Text("alloy-profile-files-v1");
    return KeyedName(lookup_key, out.bytes);
  }

  SecretKey PrivateKey(const RecordInfo& info) const {
    return DeriveKey(profile_key, RecordBinding(profile, info),
        base::as_byte_span(std::string_view("alloy-profile-private-key-v1")));
  }

  FileStatus CreatePrivateTree() {
    auto record = std::make_unique<Record>();
    record->profile_private = true;
    record->info.id = base::UnguessableToken::Create();
    record->info.generation = base::UnguessableToken::Create();
    record->info.directory = PrivateDirectory();
    record->info.created_us = NowMicros();
    record->key = PrivateKey(record->info);
    InitializeRecordKeys(*record);
    auto status = root->Child(record->info.directory, true, &record->objects);
    if (status == FileStatus::kOk) {
      record->dirty = true;
      private_record = record->info.id;
      records.emplace(record->info.id, std::move(record));
    }
    return status;
  }

  std::set<ObjectId> LiveDirectories() const {
    std::set<ObjectId> live{catalogue_directory};
    live.insert(deleting.begin(), deleting.end());
    for (const auto& [id, record] : records) {
      live.insert(record->info.directory);
    }
    return live;
  }

  /// Validate original capability and current fences; only retirement may bypass site writes.
  FileStatus Check(const RecordCapability& cap, StorePurpose purpose,
                    StorageAccess access, Record** out, bool retirement = false) {
    auto status = Admission();
    if (status != FileStatus::kOk) {
      return status;
    }
    const auto found = records.find(cap.record());
    if (cap.profile() != profile || found == records.end() ||
        cap.generation() != found->second->info.generation ||
        IsProfileStorePurpose(purpose) != found->second->profile_private) {
      return FileStatus::kDenied;
    }
    *out = found->second.get();
    // Before the capability is asked, which is revoked by then: a refusal would mean
    // that the site was locked or deleted.
    if (found->second->info.damaged) {
      return FileStatus::kIntegrity;
    }
    if (!cap.Allows(purpose, access)) {
      return FileStatus::kDenied;
    }
    if (!retirement && !site_deletion_fence.is_empty() &&
        !found->second->profile_private && access == StorageAccess::kWriteRecordFiles)
      return FileStatus::kBusy;
    return FileStatus::kOk;
  }

  FileStatus CheckHandle(RecordFile& handle, StorageAccess access,
                          Record** record) {
    if (handle.closed_) {
      return FileStatus::kDenied;
    }
    return Check(handle.capability_, handle.purpose_, access, record);
  }

  FileStatus GetEntry(Record& record, uint32_t purpose, const ObjectId& parent,
                       std::string_view name, NamespaceEntry* entry) {
    WipedBytes value;
    const auto key = NameKey(record, purpose, parent, name);
    auto status = Names(record).Get(record.names, key, &value.bytes);
    if (status != FileStatus::kOk) {
      return status;
    }
    // Callers may resolve a name into the same entry that supplied parent/name.
    // Decode and validate separately: assigning a heap-sized name first would
    // invalidate the borrowed input string_view and produce false integrity
    // failures (journals, temp names, nested paths, stat/remove/rename alike).
    NamespaceEntry decoded;
    status = DecodeEntry(value.bytes, &decoded);
    if (status != FileStatus::kOk || decoded.purpose != purpose ||
        decoded.parent != parent || decoded.name != name) {
      return FileStatus::kIntegrity;
    }
    *entry = std::move(decoded);
    return FileStatus::kOk;
  }

  FileStatus PutEntry(Record& record, const NamespaceEntry& entry,
                       ObjectRef* names, ObjectUpdate* update) {
    Encoder value;
    value.U32(1);
    value.U32(entry.purpose);
    value.Raw(entry.parent);
    value.Text(entry.name);
    value.U32(entry.directory ? 1 : 0);
    value.U64(entry.modified_us);
    value.FileRoot(entry.root);
    ObjectRef updated;
    const auto status = Names(record).Put(*names,
        NameKey(record, entry.purpose, entry.parent, entry.name), value.bytes,
        &updated, update);
    if (status == FileStatus::kOk) {
      *names = updated;
    }
    return status;
  }

  FileStatus Parent(Record& record, uint32_t purpose, std::string_view path,
                     ObjectId* parent, std::string* name,
                     std::vector<ObjectId>* ancestors = nullptr) {
    std::vector<std::string> parts;
    auto status = Components(path, &parts);
    if (status != FileStatus::kOk || parts.empty()) {
      return FileStatus::kInvalid;
    }
    *parent = ObjectId{};
    if (ancestors) {
      ancestors->push_back(*parent);
    }
    for (size_t i = 0; i + 1 < parts.size(); ++i) {
      NamespaceEntry entry;
      status = GetEntry(record, purpose, *parent, base::span(parts)[i], &entry);
      if (status != FileStatus::kOk) {
        return status;
      }
      if (!entry.directory) {
        return FileStatus::kNotDirectory;
      }
      *parent = entry.root.file_id;
      if (ancestors) {
        ancestors->push_back(*parent);
      }
    }
    *name = parts.back();
    return FileStatus::kOk;
  }

  using EntryVisitor = std::function<FileStatus(const ObjectId&,
                                                const NamespaceEntry&)>;
  FileStatus VisitEntries(Record& record, const EntryVisitor& visitor,
                          std::set<ObjectId>* objects = nullptr) {
    return Names(record).Visit(record.names,
        [&](const ObjectId& key, base::span<const uint8_t> value) {
          NamespaceEntry entry;
          auto status = DecodeEntry(value, &entry);
          if (status != FileStatus::kOk ||
              key != NameKey(record, entry.purpose, entry.parent, entry.name) ||
              IsProfileStorePurpose(PurposeForTag(entry.purpose)) != record.profile_private) {
            return FileStatus::kIntegrity;
          }
          return visitor(key, entry);
        }, objects);
  }

  RecordFileInfo Info(Record& record, const NamespaceEntry& entry) {
    auto info = EntryInfo(entry);
    const auto found = record.files.find(entry.root.file_id);
    if (found != record.files.end()) {
      info.length = found->second->contents->root().length + found->second->pending_append.size();
      info.modified_us = found->second->entry.modified_us;
    }
    return info;
  }

  FileStatus PutRecord(Record& record, ObjectRef* into, ObjectUpdate* update) {
    Encoder value;
    value.U32(record.profile_private ? 2 : 3);
    value.Token(record.info.id);
    value.Token(record.info.generation);
    value.Text(record.info.domain);
    value.U64(record.info.created_us);
    value.Blob(record.info.metadata);
    value.Blob(record.wrapped_key);
    value.Ref(record.names);
    if (!record.profile_private) value.U64(record.info.last_visit_us);
    ObjectRef updated;
    const auto status = CatalogueTree().Put(*into, record.info.directory,
                                             value.bytes, &updated, update);
    if (status == FileStatus::kOk) {
      *into = updated;
    }
    return status;
  }

  FileStatus LoadRecord(const ObjectId& directory,
                         base::span<const uint8_t> value) {
    auto record = std::make_unique<Record>();
    Decoder in(value);
    const auto kind = in.U32();
    if (kind != 1 && kind != 2 && kind != 3) {
      return FileStatus::kIntegrity;
    }
    record->profile_private = kind == 2;
    record->info.directory = directory;
    record->info.id = in.Token();
    record->info.generation = in.Token();
    record->info.domain = in.Text(255);
    record->info.created_us = static_cast<int64_t>(in.U64());
    const auto metadata = in.Blob(kMaxRecordMetadata);
    record->info.metadata.assign(metadata.begin(), metadata.end());
    const auto wrapped = in.Blob(80);
    record->wrapped_key.assign(wrapped.begin(), wrapped.end());
    record->names = in.Ref();
    if (kind == 3) record->info.last_visit_us = static_cast<int64_t>(in.U64());
    const auto expected = record->profile_private ? PrivateDirectory()
        : KeyedName(lookup_key, base::as_byte_span(record->info.domain));
    if (!in.Done() || record->info.domain.empty() != record->profile_private ||
        record->info.directory != expected || directory == catalogue_directory ||
        records.contains(record->info.id) ||
        (record->profile_private && (!private_record.is_empty() ||
                                      !record->wrapped_key.empty()))) {
      return FileStatus::kIntegrity;
    }
    auto status = FileStatus::kOk;
    if (record->profile_private) {
      record->key = PrivateKey(record->info);
      private_record = record->info.id;
    } else {
      status = UnwrapKey(wrapping_key, record->wrapped_key,
                          RecordBinding(profile, record->info), &record->key);
    }
    if (status != FileStatus::kOk) {
      return status;
    }
    InitializeRecordKeys(*record);
    status = OpenNames(*record);
    if (status == FileStatus::kTryAgain ||
        (status != FileStatus::kOk && record->profile_private)) {
      return status;
    }
    // A damaged site is listed like the others. If it was missing here, the cleanup
    // of the root would remove its directory and a new record would take its place.
    auto& loaded = *records.emplace(record->info.id, std::move(record)).first->second;
    loaded.leftovers = true;
    if (status != FileStatus::kOk) {
      CloseRecord(loaded);
    }
    return FileStatus::kOk;
  }

  // Validates the whole namespace of a record on unlock, so that its damage is known
  // before anybody uses it. Chunk data is verified on request; missing children are
  // never interpreted as an absent native file.
  FileStatus OpenNames(Record& record) {
    const auto status = root->Child(record.info.directory, false, &record.objects);
    if (status != FileStatus::kOk) {
      return status == FileStatus::kNotFound ? FileStatus::kIntegrity : status;
    }
    return VisitEntries(record, [](const ObjectId&, const NamespaceEntry&) {
      return FileStatus::kOk;
    });
  }

  // The full walk: authenticates every map and removes what nothing names.
  // Staged, replaced and detached objects are all accounted for, so it may run
  // between any two operations, but it costs the whole record.
  FileStatus CollectRecord(Record& record) {
    std::set<ObjectId> live;
    std::set<ObjectId> files;
    auto status = VisitEntries(record,
        [&](const ObjectId&, const NamespaceEntry& entry) {
          if (locking) {
            return FileStatus::kCancelled;
          }
          if (entry.directory) {
            return FileStatus::kOk;
          }
          if (!files.insert(entry.root.file_id).second) {
            return FileStatus::kIntegrity;
          }
          const auto active = record.files.find(entry.root.file_id);
          const auto status = active != record.files.end()
              ? active->second->contents->Reachable(&live, &locking)
              : FileObjects(record, entry, &live, &locking);
          // What its map cannot name any more goes, and the next read finds out.
          return status == FileStatus::kIntegrity &&
                         IsDerivedFile(PurposeForTag(entry.purpose), entry.name)
                     ? FileStatus::kOk : status;
        }, &live);
    if (status != FileStatus::kOk) {
      return status;
    }
    if (fault) {
      status = fault(PublishFence::kRecordWalked, record.objects->path());
      if (status != FileStatus::kOk) {
        return status;
      }
    }
    // An unlinked/overwritten file may still have native handles. Its objects
    // remain live until those handles close, but it has no namespace entry and
    // can never be reopened or resurrect its detached name.
    for (auto& [id, file] : record.files) {
      if (!files.contains(id)) {
        status = file->contents->Reachable(&live, &locking);
        if (status != FileStatus::kOk) {
          return status;
        }
      }
    }
    status = record.objects->Prune(live, &locking);
    record.leftovers = status != FileStatus::kOk;
    return status;
  }

  FileStatus FileObjects(Record& record, const NamespaceEntry& entry,
                         std::set<ObjectId>* objects,
                         const std::atomic<bool>* stop = nullptr) {
    const auto purpose = PurposeForTag(entry.purpose);
    return EncryptedFileContents::Reachable(*record.objects, record.key,
        record.issuer->Issue(purpose), purpose, entry.root, objects,
        stop);
  }

  void ReportLeftovers(Record& record) {
    if (record.info.damaged) return;
    record.leftovers = true;
    if (leftover_observer) {
      leftover_observer();
    }
  }

  // Nothing names this content any more. Costs its own size only.
  void RetireContents(Record& record, FileStatus status,
                      const std::set<ObjectId>& objects) {
    if (status != FileStatus::kOk) {
      // Removing a file never depended on reading it. Let the walk find what
      // this map can no longer list.
      ReportLeftovers(record);
      return;
    }
    for (const auto& id : objects) {
      record.objects->Retire(id);
    }
  }

  // Makes |names| the live namespace of the record. Its objects are written
  // first: if the disk refuses them, the operation fails, nothing has changed
  // and the profile stays usable. Later failures belong to the publication.
  FileStatus AcceptNames(Record& record, const ObjectRef& names,
                         ObjectUpdate* update) {
    const auto status = record.objects->WriteStaged();
    if (status != FileStatus::kOk) {
      return status;
    }
    record.names = names;
    update->Accept();
    record.dirty = true;
    return FileStatus::kOk;
  }

  // The file lost its name. Open handles keep its content until they close.
  void Detach(Record& record, const NamespaceEntry& entry) {
    const auto active = record.files.find(entry.root.file_id);
    if (active != record.files.end() && active->second->handles) {
      active->second->linked = false;
      active->second->dirty = false;
      return;
    }
    if (entry.directory) {
      return;
    }
    std::set<ObjectId> objects;
    if (active != record.files.end()) {
      const auto status = active->second->contents->Reachable(&objects);
      RetireContents(record, status, objects);
      active->second->contents->Revoke();
      record.files.erase(active);
    } else {
      const auto status = FileObjects(record, entry, &objects);
      RetireContents(record, status, objects);
    }
  }

  // Everything accepted that the disk still has to take, except what |writer|
  // buffers: its next write counts that itself.
  uint64_t PromisedBytes(const RecordFileState* writer) const {
    uint64_t bytes = catalogue_objects->staged_bytes();
    for (const auto& [id, record] : records) {
      if (record->info.damaged) continue;
      bytes += record->objects->staged_bytes();
      for (const auto& [file_id, file] : record->files) {
        if (file->dirty) {
          bytes += SealedEntryBound();
        }
        if (file.get() != writer && !file->pending_append.empty()) {
          bytes += SealedContentBound(file->pending_append.size());
        }
        if (const uint64_t held = file->held_bytes) {
          bytes += SealedContentBound(held);
        }
      }
    }
    return bytes;
  }

  // Asked before a store adds data, so that a full disk is an answer to the
  // store and not a failed publication, which has to close the profile. The
  // settings owner is not asked: it lives on the reserve, like deletion.
  FileStatus CheckRoom(const Record& record, StorePurpose purpose,
                       uint64_t bytes,
                       const RecordFileState* writer = nullptr) const {
    if (record.profile_private || purpose == StorePurpose::kSiteSettings) {
      return FileStatus::kOk;
    }
    return HasRoomToWrite(free_space ? free_space() : root->FreeSpace(),
                          PromisedBytes(writer), bytes)
               ? FileStatus::kOk : FileStatus::kNoSpace;
  }

  // For a write to |file|. One that adds nothing needs no room.
  FileStatus CheckRoomToAdd(const Record& record, StorePurpose purpose,
                            const RecordFileState& file, size_t added) const {
    return added ? CheckRoom(record, purpose, file.pending_append.size() + added, &file)
                 : FileStatus::kOk;
  }

  FileStatus FlushAppend(Record& record, RecordFileState& file) {
    if (file.pending_append.empty()) return FileStatus::kOk;
    const auto status = file.contents->Write(file.contents->root().length,
                                               file.pending_append);
    if (status == FileStatus::kOk) {
      Cleanse(file.pending_append);
      file.pending_append.clear();
      file.dirty = true;
    }
    return status;
  }

  // Lock ends every handle, so files without a name end here too.
  void EndDetachedFiles() {
    for (auto& [id, record] : records) {
      if (record->info.damaged) continue;
      for (auto it = record->files.begin(); it != record->files.end();) {
        auto& file = *it->second;
        if (file.linked) {
          ++it;
          continue;
        }
        std::set<ObjectId> objects;
        const auto status = file.contents->Reachable(&objects);
        RetireContents(*record, status, objects);
        Cleanse(file.pending_append);
        file.pending_append.clear();
        file.contents->Revoke();
        it = record->files.erase(it);
      }
    }
  }

  // |failed| is what the caller makes of a failed publication when it cannot tell what
  // is on disk. It is also the reason that the files close with.
  FileStatus Commit(bool retiring_key = false, std::optional<FileStatus> failed = std::nullopt) {
    const auto admitted = Admission();
    if (admitted != FileStatus::kOk) return admitted;
    auto status = CommitRoots(retiring_key);
    if (status != FileStatus::kOk) {
      // Another program can use up the reserve, and a lock does not wait for a file
      // descriptor. Both promise an open profile, so a publication that failed for
      // one of them reports an I/O error.
      if (status == FileStatus::kNoSpace || status == FileStatus::kTryAgain) status = FileStatus::kIo;
      if (failed) status = *failed;
      // Native callers may already have staged namespace/file roots. Never
      // let a later Close/Sync publish an operation whose publication failed.
      // Keep the real error (including pre-rename I/O), but revoke all access
      // and require authoritative reopen instead of replaying mutable state.
      CloseWith(status);
    }
    return status;
  }

  // For a caller that only wants its own changes durable. |before| is how many
  // holders had left the barrier when it asked, so its changes are among theirs.
  // If a publication covered those while the caller waited, another one would add
  // nothing for it. A failed publication has set |failure|, for every waiter.
  FileStatus CommitSince(uint64_t before) {
    const auto admitted = Admission();
    if (admitted != FileStatus::kOk) return admitted;
    if (published_through && *published_through >= before) {
      return FileStatus::kOk;
    }
    return Commit();
  }

  // Seals what is left of the changes to the files of one record, and its new names.
  FileStatus SealChanges(Record& record) {
    auto names = record.names;
    ObjectUpdate names_update(*record.objects);
    for (auto& [file_id, file] : record.files) {
      auto status = FlushAppend(record, *file);
      if (status != FileStatus::kOk) return status;
      if (file->dirty && file->linked) {
        file->entry.root = file->contents->root();
        status = PutEntry(record, file->entry, &names, &names_update);
        if (status != FileStatus::kOk) {
          return status;
        }
        record.dirty = true;
      }
    }
    record.names = names;
    names_update.Accept();
    return FileStatus::kOk;
  }

  // Writes the next root. What it names is live, and |revision| goes up, only if the
  // caller then says so.
  FileStatus PublishRoot(const ObjectRef& next_catalogue,
                         base::span<const uint8_t> bootstrap) {
    Encoder body;
    body.U32(1);
    body.Token(profile);
    body.U64(revision + 1);
    body.Raw(catalogue_directory);
    body.Ref(next_catalogue);
    WipedPage root_page;
    base::span(root_page.page).first(body.bytes.size()).copy_from(body.bytes);
    return root->PublishRoot(profile_key, bootstrap, root_page.page);
  }

  // Whether anything waits for the next publication.
  bool HasUnpublishedChanges() const {
    return std::ranges::any_of(records, [](const auto& entry) {
      const Record& record = *entry.second;
      return !record.info.damaged &&
             (record.dirty || std::ranges::any_of(record.files, [](const auto& open) {
                const RecordFileState& file = *open.second;
                return file.linked && (file.dirty || !file.pending_append.empty());
              }));
    });
  }

  FileStatus CommitRoots(bool retiring_key) {
    auto status = Admission();
    if (status != FileStatus::kOk) {
      return status;
    }
    if (revision == kMaxPublications) {
      return FileStatus::kInvalid;
    }
    auto next_catalogue = catalogue;
    ObjectUpdate catalogue_update(*catalogue_objects);
    // One step at a time for all changed records: their objects, then their
    // directories, then the catalogue that names them, then the root.
    std::vector<ObjectDirectory*> changed;
    for (auto& [id, record] : records) {
      if (record->info.damaged) continue;
      status = SealChanges(*record);
      if (status == FileStatus::kIntegrity && !record->profile_private) {
        // Nothing is published yet. The others go on without this site.
        CloseRecord(*record);
        continue;
      }
      if (status != FileStatus::kOk) return status;
      if (record->dirty) {
        changed.push_back(record->objects.get());
      }
    }
    status = ObjectDirectory::SyncAll(changed);
    if (status != FileStatus::kOk) {
      return status;
    }
    for (auto& [id, record] : records) {
      if (record->dirty) {
        status = PutRecord(*record, &next_catalogue, &catalogue_update);
        if (status != FileStatus::kOk) {
          return status;
        }
      }
    }
    status = catalogue_objects->Sync();
    if (status != FileStatus::kOk) {
      return status;
    }
    status = PublishRoot(next_catalogue, public_bootstrap);
    if (status != FileStatus::kOk) {
      return status;
    }
    catalogue = next_catalogue;
    catalogue_update.Accept();
    ++revision;
    status = catalogue_objects->UnlinkObsolete();
    if (status == FileStatus::kOk && retiring_key) {
      // A deletion is acknowledged for what the directory really holds, not
      // for what the bookkeeping says was in it.
      std::set<ObjectId> live;
      status = CatalogueTree().Reachable(catalogue, &live);
      if (status == FileStatus::kOk) {
        status = catalogue_objects->Prune(live);
      }
    }
    if (status != FileStatus::kOk) {
      // Publication succeeded but key-envelope retirement did not. Reopen
      // must complete authenticated cleanup before admitting records again.
      return FileStatus::kCommitUncertain;
    }
    std::vector<ObjectDirectory*> all;
    for (auto& [id, record] : records) {
      if (!record->info.damaged) all.push_back(record->objects.get());
    }
    if (ObjectDirectory::UnlinkAllObsolete(all) != FileStatus::kOk) {
      return FileStatus::kCommitUncertain;
    }
    for (auto& [id, record] : records) {
      record->dirty = false;
      for (auto& [file_id, file] : record->files) {
        file->dirty = false;
      }
    }
    published_through = mutex.completed();
    return FileStatus::kOk;
  }

  // Stage immutable ciphertext and COW namespace roots before publishing any
  // of them to live state. The enclosing coordinator mutex is the transaction
  // barrier; no other native adapter can publish an intermediate shard root.
  /// Stage authenticated settings atomically, allowing reference pruning during retirement.
  /// |at| is the record that an error belongs to, or null.
  FileStatus StageSettings(base::span<const SettingsReplacement> replacements, Record** at,
                           base::UnguessableToken deleting_record = {}) {
    *at = nullptr;
    struct Update {
      explicit Update(Record& record)
          : names(record.names), objects(*record.objects) {}
      ObjectRef names;
      ObjectUpdate objects;
      std::vector<NamespaceEntry> detached;
    };
    std::map<Record*, Update> updates;
    std::set<std::tuple<base::UnguessableToken, uint32_t, ObjectId, std::string>> selected;
    for (const auto& replacement : replacements) {
      if ((replacement.purpose != StorePurpose::kSiteSettings &&
           replacement.purpose != StorePurpose::kProfileSettings) ||
          replacement.bytes.size() > 64 * 1024 * 1024 ||
          replacement.capability.record() == deleting_record) {
        return FileStatus::kInvalid;
      }
      Record* record = nullptr;
      auto status = Check(replacement.capability, replacement.purpose,
                          StorageAccess::kWriteRecordFiles, &record, !deleting_record.is_empty());
      *at = record;
      if (status != FileStatus::kOk) return status;
      const auto tag = PersistentStoreTag(replacement.purpose);
      NamespaceEntry entry;
      status = Parent(*record, tag, replacement.name, &entry.parent, &entry.name);
      if (status != FileStatus::kOk) return status;
      if (!selected.emplace(record->info.id, tag, entry.parent, entry.name).second) {
        return FileStatus::kInvalid;
      }
      auto& update = updates.try_emplace(record, *record).first->second;
      NamespaceEntry old;
      status = GetEntry(*record, tag, entry.parent, entry.name, &old);
      if (status == FileStatus::kOk) {
        if (old.directory) return FileStatus::kIsDirectory;
        // A replacement cannot turn corrupted existing content into an
        // apparently successful fresh settings file, even after startup load.
        std::unique_ptr<EncryptedFileContents> previous;
        status = EncryptedFileContents::Open(*record->objects, record->key,
            replacement.capability, replacement.purpose, old.root, &previous);
        if (status != FileStatus::kOk) return status;
        if (old.root.length > 64 * 1024 * 1024) return FileStatus::kInvalid;
        WipedPage page;
        for (uint64_t offset = 0; offset < old.root.length; offset += page.page.size()) {
          size_t read = 0;
          const auto count = static_cast<size_t>(
              std::min<uint64_t>(page.page.size(), old.root.length - offset));
          status = previous->Read(offset, base::span(page.page).first(count), &read);
          if (status != FileStatus::kOk) return status;
          if (read != count) return FileStatus::kIntegrity;
        }
        update.detached.push_back(old);
      } else if (status != FileStatus::kNotFound) {
        return status;
      }
      std::unique_ptr<EncryptedFileContents> contents;
      status = EncryptedFileContents::Create(*record->objects, record->key,
          replacement.capability, replacement.purpose, &contents);
      if (status == FileStatus::kOk) status = contents->Write(0, replacement.bytes, &update.objects);
      if (status != FileStatus::kOk) return status;
      entry.purpose = tag;
      entry.modified_us = NowMicros();
      entry.root = contents->root();
      status = PutEntry(*record, entry, &update.names, &update.objects);
      if (status != FileStatus::kOk) return status;
    }
    *at = nullptr;
    // All records or none: write everything before the first one changes.
    for (auto& [record, update] : updates) {
      const auto status = record->objects->WriteStaged();
      if (status != FileStatus::kOk) return status;
    }
    for (auto& [record, update] : updates) {
      const auto status = AcceptNames(*record, update.names, &update.objects);
      if (status != FileStatus::kOk) return status;
      for (const auto& old : update.detached) Detach(*record, old);
    }
    return FileStatus::kOk;
  }

  FileStatus OpenNative(const RecordCapability& cap, StorePurpose purpose,
                          std::string_view path, RecordOpen mode,
                          std::weak_ptr<RecordFileSystem> owner,
                          std::shared_ptr<RecordFile>* out, Record** worked_on,
                          bool* only_derived) {
    Record*& record = *worked_on;
    auto status = Check(cap, purpose,
        mode == RecordOpen::kOpen ? StorageAccess::kReadRecordFiles
                                  : StorageAccess::kWriteRecordFiles, &record);
    if (status != FileStatus::kOk) {
      return status;
    }
    // The settings owner reads one small file of every record right after
    // unlock. Its records are cleaned by their stores or in the background.
    if (record->leftovers && purpose != StorePurpose::kSiteSettings &&
        purpose != StorePurpose::kProfileSettings) {
      status = CollectRecord(*record);
      if (status != FileStatus::kOk) {
        ReportLeftovers(*record);
        return status;
      }
    }
    const auto tag = PersistentStoreTag(purpose);
    NamespaceEntry entry;
    status = Parent(*record, tag, path, &entry.parent, &entry.name);
    if (status != FileStatus::kOk) {
      return status;
    }
    NamespaceEntry existing;
    status = GetEntry(*record, tag, entry.parent, entry.name, &existing);
    const bool create = status == FileStatus::kNotFound;
    if (create && mode == RecordOpen::kOpen) {
      return status;
    }
    if (!create && status != FileStatus::kOk) {
      return status;
    }
    if (create) {
      status = CheckRoom(*record, purpose, 0);
      if (status != FileStatus::kOk) return status;
    }
    if (!create && (mode == RecordOpen::kCreate || existing.directory)) {
      return existing.directory ? FileStatus::kIsDirectory : FileStatus::kExists;
    }
    std::shared_ptr<RecordFileState> state;
    if (!create) {
      entry = existing;
      const auto found = record->files.find(entry.root.file_id);
      if (found != record->files.end()) {
        state = found->second;
      }
    }
    if (!state) {
      state = std::make_shared<RecordFileState>();
      if (create) {
        status = EncryptedFileContents::Create(*record->objects, record->key,
                                                 cap, purpose, &state->contents);
        entry.purpose = tag;
        entry.modified_us = NowMicros();
        if (status == FileStatus::kOk) {
          entry.root = state->contents->root();
        }
      } else {
        status = EncryptedFileContents::Open(*record->objects, record->key,
            cap, purpose, entry.root, &state->contents);
        *only_derived = status == FileStatus::kIntegrity && IsDerivedFile(purpose, path);
      }
      if (status != FileStatus::kOk) {
        return status;
      }
      state->entry = entry;
      record->files.emplace(entry.root.file_id, state);
    }
    if (create || mode == RecordOpen::kCreateOrTruncate) {
      if (!create) {
        status = FlushAppend(*record, *state);
        if (status != FileStatus::kOk) return status;
        status = state->contents->SetLength(0);
        if (status != FileStatus::kOk) {
          return status;
        }
        state->entry.modified_us = NowMicros();
      }
      state->dirty = true;
      status = Commit();
      if (status == FileStatus::kOk && record->info.damaged) status = FileStatus::kIntegrity;
      if (status != FileStatus::kOk) {
        return status;
      }
    }
    ++state->handles;
    out->reset(new RecordFile(std::move(owner), cap, purpose, std::move(state)));
    return FileStatus::kOk;
  }
};

RecordFileSystem::RecordFileSystem(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)),
      profile_issuer_(impl_->records.at(impl_->private_record)->issuer),
      steps_(impl_->root->steps()) {
  impl_->root->WaitForDescriptorsUntil(&impl_->locking);
  impl_->catalogue_objects->WaitForDescriptorsUntil(&impl_->locking);
  impl_->ForEachDirectory([this](ObjectDirectory& objects) {
    objects.WaitForDescriptorsUntil(&impl_->locking);
  });
}
RecordFileSystem::~RecordFileSystem() {
  Lock();
}

FileStatus RecordFileSystem::Create(const base::FilePath& path,
                                     SecretKey profile_key,
                                     std::vector<uint8_t> public_bootstrap,
                                     std::shared_ptr<RecordFileSystem>* out) {
  // Made beside its place, so that nobody ever finds a part of a profile there.
  const auto place = path.StripTrailingSeparators();
  if (ObjectDirectory::IsUnfinishedPlace(place)) {
    return FileStatus::kInvalid;
  }
  if (base::IsLink(place) || base::PathExists(place)) {
    return FileStatus::kExists;
  }
  const auto unfinished = ObjectDirectory::UnfinishedPlace(place);
  auto status = ObjectDirectory::RemoveUnfinished(unfinished);
  if (status != FileStatus::kOk && status != FileStatus::kNotFound) {
    return status;
  }
  auto impl = std::make_unique<Impl>(std::move(profile_key));
  status = ObjectDirectory::Open(unfinished, true, true, &impl->root);
  if (status != FileStatus::kOk) {
    return status == FileStatus::kExists ? FileStatus::kBusy : status;
  }
  impl->profile = base::UnguessableToken::Create();
  impl->public_bootstrap = std::move(public_bootstrap);
  impl->InitializeKeys();
  status = impl->root->Child(impl->catalogue_directory, true,
                              &impl->catalogue_objects);
  if (status == FileStatus::kOk) {
    status = impl->CreatePrivateTree();
  }
  if (status == FileStatus::kOk) {
    status = impl->Commit();
  }
  if (status == FileStatus::kOk) {
    status = impl->root->MoveTo(place);
  }
  if (status == FileStatus::kOk) {
    impl->catalogue_objects->MovedInto(*impl->root);
    for (const auto& [_, record] : impl->records) {
      record->objects->MovedInto(*impl->root);
    }
  }
  if (status == FileStatus::kOk) {
    *out = std::shared_ptr<RecordFileSystem>(
        new RecordFileSystem(std::move(impl)));
  } else {
    // The next creation does this again if it can't be done now.
    std::ignore = impl->root->RemoveUnfinished();
  }
  return status;
}

FileStatus RecordFileSystem::Open(const base::FilePath& path,
                                   SecretKey profile_key,
                                   std::shared_ptr<RecordFileSystem>* out) {
  auto impl = std::make_unique<Impl>(std::move(profile_key));
  auto status = ObjectDirectory::Open(path, false, true, &impl->root);
  if (status != FileStatus::kOk) {
    return status;
  }
  WipedPage page;
  status = impl->root->ReadRoot(impl->profile_key, &page.page,
                                 &impl->public_bootstrap);
  if (status != FileStatus::kOk) {
    return status;
  }
  Decoder in(page.page);
  if (in.U32() != 1) {
    return FileStatus::kIntegrity;
  }
  impl->profile = in.Token();
  impl->revision = in.U64();
  const auto directory = in.Id();
  impl->catalogue = in.Ref();
  if (!in.valid || impl->revision == 0 || impl->revision > kMaxPublications ||
      !std::ranges::all_of(in.remaining, [](auto b) { return b == 0; })) {
    return FileStatus::kIntegrity;
  }
  impl->InitializeKeys();
  if (directory != impl->catalogue_directory) {
    return FileStatus::kIntegrity;
  }
  status = impl->root->Child(directory, false, &impl->catalogue_objects);
  if (status != FileStatus::kOk) {
    return status == FileStatus::kNotFound ? FileStatus::kIntegrity : status;
  }
  status = impl->CatalogueTree().Visit(impl->catalogue,
      [&](const ObjectId& id, base::span<const uint8_t> bytes) {
        return impl->LoadRecord(id, bytes);
      });
  if (status == FileStatus::kOk && impl->private_record.is_empty()) {
    return FileStatus::kIntegrity;
  }
  if (status != FileStatus::kOk) {
    return status;
  }
  std::set<ObjectId> live;
  status = impl->CatalogueTree().Reachable(impl->catalogue, &live);
  if (status == FileStatus::kOk) {
    status = impl->catalogue_objects->Prune(live);
  }
  if (status == FileStatus::kOk) {
    // No keys or record access are returned before the key envelopes and the
    // directories of deleted records are gone. Leftover objects of live records
    // hold no key; CollectRecord() removes them.
    status = impl->root->CleanupRoot(impl->LiveDirectories(), /*leave_strangers=*/true);
  }
  if (status == FileStatus::kOk) {
    *out = std::shared_ptr<RecordFileSystem>(
        new RecordFileSystem(std::move(impl)));
  }
  return status;
}

FileStatus RecordFileSystem::ReadBootstrap(const base::FilePath& path,
                                            std::vector<uint8_t>* out) {
  std::unique_ptr<ObjectDirectory> directory;
  auto status = ObjectDirectory::Open(path, false, true, &directory);
  return status == FileStatus::kOk ? directory->ReadBootstrap(out) : status;
}

FileStatus RecordFileSystem::Lock() {
  impl_->locking = true;
  // Keys go before anyone else gets another turn.
  std::lock_guard lock(impl_->mutex.urgent());
  if (!impl_->open) {
    return FileStatus::kOk;
  }
  if (impl_->Admission() == FileStatus::kOk) {
    impl_->EndDetachedFiles();
  }
  const auto status = impl_->Commit();
  impl_->WipeKeys();
  impl_->records.clear();
  impl_->deleting.clear();
  impl_->catalogue_objects.reset();
  impl_->root.reset();
  impl_->open = false;
  return status;
}

bool RecordFileSystem::unlocked() const {
  return impl_->Admission() == FileStatus::kOk;
}
uint64_t RecordFileSystem::written_steps() const {
  return *steps_;
}
FileStatus RecordFileSystem::failure() const {
  return impl_->failure;
}
void RecordFileSystem::SetDamageObserver(DamageObserver observer) {
  std::lock_guard lock(impl_->mutex);
  impl_->damage_observer = std::move(observer);
  if (!impl_->damage_observer) return;
  for (const auto& [id, record] : impl_->records) {
    if (record->info.damaged) impl_->damage_observer(record->info.domain);
  }
}
void RecordFileSystem::ReportDamage(base::UnguessableToken id) {
  std::lock_guard lock(impl_->mutex);
  if (impl_->Admission() != FileStatus::kOk) return;
  const auto found = impl_->records.find(id);
  if (found != impl_->records.end()) impl_->CloseRecord(*found->second);
}
void RecordFileSystem::SetFailureObserver(std::function<void(FileStatus)> observer) {
  {
    std::lock_guard lock(impl_->failure_mutex);
    if (impl_->failure == FileStatus::kOk) {
      impl_->failure_observer = std::move(observer);
      return;
    }
  }
  if (observer) observer(impl_->failure);
}
base::UnguessableToken RecordFileSystem::profile_id() const {
  return impl_->Admission() == FileStatus::kOk ? impl_->profile
                                              : base::UnguessableToken();
}
std::vector<uint8_t> RecordFileSystem::bootstrap() const {
  std::lock_guard lock(impl_->mutex);
  return impl_->public_bootstrap;
}
FileStatus RecordFileSystem::CheckBootstrapKey(UnwrapBootstrap unwrap, bool* matches) {
  *matches = false;
  std::lock_guard lock(impl_->mutex);
  const auto status = impl_->Admission();
  if (status != FileStatus::kOk) return status;
  SecretKey key;
  // An envelope that opens is not enough: it must hold the key of these files.
  *matches = unwrap(impl_->public_bootstrap, &key) == FileStatus::kOk &&
             SameKey(key, impl_->profile_key);
  return FileStatus::kOk;
}

FileStatus RecordFileSystem::ReplaceBootstrap(base::FunctionRef<bool()> admitted,
                                              WrapBootstrap wrap) {
  std::lock_guard lock(impl_->mutex);
  // From here on a lock has to wait. One that came before this wins.
  if (!admitted() || impl_->locking || !impl_->open) return FileStatus::kDenied;
  // Files that an error has closed: its status would say something about this call.
  if (impl_->Admission() != FileStatus::kOk) return FileStatus::kIo;
  if (impl_->revision == kMaxPublications) return FileStatus::kInvalid;
  std::vector<uint8_t> next;
  auto status = wrap(impl_->profile_key, &next);
  if (status != FileStatus::kOk) return status;
  if (!HasRoomToPublishTwice(impl_->free_space ? impl_->free_space() : impl_->root->FreeSpace(),
                             impl_->PromisedBytes(nullptr))) {
    return FileStatus::kNoSpace;
  }
  // On its own, and first. If it fails, the files close like after any failed
  // publication, and whichever root is in place has the old bootstrap. So that is
  // never uncertain.
  if (impl_->HasUnpublishedChanges() && impl_->Commit() != FileStatus::kOk) {
    return FileStatus::kIo;
  }
  if (impl_->revision == kMaxPublications) return FileStatus::kInvalid;
  // Nothing else is staged now, so a failure before the rename costs nothing: the
  // old root goes on, and the files stay open.
  status = impl_->PublishRoot(impl_->catalogue, next);
  if (status == FileStatus::kOk) {
    impl_->public_bootstrap = std::move(next);
    ++impl_->revision;
  }
  return impl_->Observe(status);
}

FileStatus RecordFileSystem::Sync() {
  const auto before = impl_->mutex.completed();
  std::lock_guard lock(impl_->mutex);
  return impl_->Observe(impl_->CommitSince(before));
}
void RecordFileSystem::SetLeftoverObserver(std::function<void()> observer) {
  std::lock_guard lock(impl_->mutex);
  impl_->leftover_observer = std::move(observer);
}

FileStatus RecordFileSystem::CollectLeftovers(LeftoverRound* round) {
  round->more = false;
  std::lock_guard lock(impl_->mutex);
  auto status = impl_->Admission();
  if (status != FileStatus::kOk) {
    return status;
  }
  const auto pending = [&](const auto& entry) {
    return entry.second->leftovers && !round->failed.contains(entry.first);
  };
  const auto found = std::ranges::find_if(impl_->records, pending);
  if (found == impl_->records.end()) {
    return FileStatus::kOk;
  }
  status = impl_->Observe(impl_->CollectRecord(*found->second), found->second.get());
  if (status == FileStatus::kCancelled || impl_->Admission() != FileStatus::kOk) {
    return status;
  }
  // A damaged record is closed. There is nothing to try again.
  if (status != FileStatus::kOk && found->second->leftovers) {
    round->failed.insert(found->first);
  }
  round->more = std::ranges::any_of(impl_->records, pending);
  return status;
}

/// Resolve a canonical site without admitting new records through a whole-set fence.
FileStatus RecordFileSystem::ResolveRecord(const GURL& url,
                                            const url::Origin& origin,
                                            bool create, RecordInfo* out) {
  std::lock_guard lock(impl_->mutex);
  auto status = impl_->Admission();
  if (status != FileStatus::kOk) {
    return status;
  }
  const auto domain = RecordDomainForPrincipal(url, origin);
  if (domain.empty()) {
    return FileStatus::kDenied;
  }
  const auto directory = KeyedName(impl_->lookup_key, base::as_byte_span(domain));
  if (impl_->deleting.contains(directory)) {
    return FileStatus::kBusy;
  }
  for (const auto& [id, record] : impl_->records) {
    if (record->info.directory == directory) {
      *out = record->info;
      return FileStatus::kOk;
    }
  }
  if (!create) {
    return FileStatus::kNotFound;
  }
  if (!impl_->site_deletion_fence.is_empty()) return FileStatus::kBusy;
  auto record = std::make_unique<Impl::Record>();
  record->info.id = base::UnguessableToken::Create();
  record->info.generation = base::UnguessableToken::Create();
  record->info.directory = directory;
  record->info.domain = domain;
  record->info.created_us = NowMicros();
  status = RandomKey(&record->key);
  if (status != FileStatus::kOk) {
    return status;
  }
  impl_->InitializeRecordKeys(*record);
  status = WrapKey(impl_->wrapping_key, record->key, record->binding,
                     &record->wrapped_key);
  if (status != FileStatus::kOk) {
    return status;
  }
  status = impl_->root->Child(directory, true, &record->objects);
  if (status == FileStatus::kExists) {
    // A deleted generation's files may still be pending. Never reuse them or
    // admit the replacement until their owned directory has been removed, or is
    // out of the way with what cannot be.
    status = impl_->root->RemoveChild(directory);
    if (status == FileStatus::kIntegrity) {
      status = impl_->root->SetAside(directory);
    }
    if (status == FileStatus::kOk) {
      status = impl_->root->Child(directory, true, &record->objects);
    }
  }
  if (status != FileStatus::kOk) {
    return impl_->Observe(status);
  }
  record->objects->SetFaultForTesting(impl_->fault);
  if (impl_->staging_limit) {
    record->objects->SetStagingLimitForTesting(*impl_->staging_limit);
  }
  record->dirty = true;
  const auto id = record->info.id;
  impl_->records.emplace(id, std::move(record));
  status = impl_->Commit();
  if (status == FileStatus::kOk) {
    *out = impl_->records.at(id)->info;
  }
  return impl_->Observe(status);
}

FileStatus RecordFileSystem::ListRecords(std::vector<RecordInfo>* out) {
  std::lock_guard lock(impl_->mutex);
  const auto status = impl_->Admission();
  if (status != FileStatus::kOk) {
    return status;
  }
  out->clear();
  for (const auto& [id, record] : impl_->records) {
    if (!record->profile_private) {
      out->push_back(record->info);
    }
  }
  return FileStatus::kOk;
}

FileStatus RecordFileSystem::RecordSize(base::UnguessableToken id, uint64_t* bytes) {
  std::lock_guard lock(impl_->mutex);
  *bytes = 0;
  auto status = impl_->Admission();
  if (status != FileStatus::kOk) return status;
  const auto found = impl_->records.find(id);
  if (found == impl_->records.end() || found->second->profile_private) return FileStatus::kNotFound;
  if (found->second->info.damaged) return FileStatus::kIntegrity;
  uint64_t total = 0;
  status = impl_->VisitEntries(*found->second, [&](const ObjectId&, const NamespaceEntry& entry) {
    if (!entry.directory) total += impl_->Info(*found->second, entry).length;
    return FileStatus::kOk;
  });
  if (status == FileStatus::kOk) *bytes = total;
  return impl_->Observe(status, found->second.get());
}

/// Persist a top-level visit only while the site's generation remains writable.
FileStatus RecordFileSystem::RecordVisit(base::UnguessableToken id, int64_t now_us) {
  std::lock_guard lock(impl_->mutex);
  const auto status = impl_->Admission();
  if (status != FileStatus::kOk) return status;
  const auto found = impl_->records.find(id);
  if (found == impl_->records.end()) return FileStatus::kNotFound;
  if (now_us <= 0 || found->second->profile_private) return FileStatus::kInvalid;
  if (found->second->info.damaged) return FileStatus::kIntegrity;
  if (!impl_->site_deletion_fence.is_empty()) return FileStatus::kBusy;
  found->second->info.last_visit_us = now_us;
  found->second->dirty = true;
  return impl_->Observe(impl_->Commit(), found->second.get());
}

/// Clamp future site clocks before decay, refusing mutation during whole-set retirement.
FileStatus RecordFileSystem::ClampFutureRecordTimes(int64_t now_us) {
  std::lock_guard lock(impl_->mutex);
  const auto status = impl_->Admission();
  if (status != FileStatus::kOk) return status;
  if (now_us <= 0) return FileStatus::kInvalid;
  if (!impl_->site_deletion_fence.is_empty()) return FileStatus::kBusy;
  bool changed = false;
  for (auto& [id, record] : impl_->records) {
    if (record->profile_private) continue;
    for (auto* time : {&record->info.created_us, &record->info.last_visit_us}) {
      if (*time <= now_us) continue;
      *time = now_us;
      // The entry of a damaged site stays as it is, so this counts for now only.
      if (!record->info.damaged) record->dirty = changed = true;
    }
  }
  return changed ? impl_->Observe(impl_->Commit()) : FileStatus::kOk;
}

/// Flush accepted writes and acquire exclusive site creation/write retirement ownership.
FileStatus RecordFileSystem::BeginSiteDeletion(base::UnguessableToken* fence) {
  if (!fence) return FileStatus::kInvalid;
  std::lock_guard lock(impl_->mutex);
  auto status = impl_->Admission();
  if (status != FileStatus::kOk) return status;
  if (!impl_->site_deletion_fence.is_empty() || !impl_->pending_deletions.empty())
    return FileStatus::kBusy;
  status = impl_->Observe(impl_->Commit());
  if (status != FileStatus::kOk) return status;
  *fence = impl_->site_deletion_fence = base::UnguessableToken::Create();
  return FileStatus::kOk;
}

/// Release the matching fence only after catalogue and pending retirement tickets are empty.
FileStatus RecordFileSystem::EndSiteDeletion(base::UnguessableToken fence) {
  std::lock_guard lock(impl_->mutex);
  const auto status = impl_->Admission();
  if (status != FileStatus::kOk) return status;
  if (fence.is_empty() || fence != impl_->site_deletion_fence) return FileStatus::kDenied;
  if (!impl_->pending_deletions.empty()) return FileStatus::kBusy;
  for (const auto& [id, record] : impl_->records)
    if (!record->profile_private) return FileStatus::kBusy;
  impl_->site_deletion_fence = {};
  return FileStatus::kOk;
}

/// Query authoritative coordinator admission without mutating or opening a backend.
FileStatus RecordFileSystem::CheckAccess(const RecordCapability& capability,
    StorePurpose purpose, StorageAccess access) {
  std::lock_guard lock(impl_->mutex);
  Impl::Record* record = nullptr;
  return impl_->Check(capability, purpose, access, &record);
}

/// Replace encrypted metadata only for an admitted writable record generation.
FileStatus RecordFileSystem::SetRecordMetadata(
    base::UnguessableToken id, base::span<const uint8_t> metadata) {
  std::lock_guard lock(impl_->mutex);
  const auto status = impl_->Admission();
  if (status != FileStatus::kOk) {
    return status;
  }
  const auto found = impl_->records.find(id);
  if (found == impl_->records.end()) {
    return FileStatus::kNotFound;
  }
  if (!found->second->profile_private && !impl_->site_deletion_fence.is_empty())
    return FileStatus::kBusy;
  if (metadata.size() > kMaxRecordMetadata) {
    return FileStatus::kInvalid;
  }
  if (found->second->info.damaged) return FileStatus::kIntegrity;
  Cleanse(found->second->info.metadata);
  found->second->info.metadata.assign(metadata.begin(), metadata.end());
  found->second->dirty = true;
  return impl_->Observe(impl_->Commit(), found->second.get());
}

RecordCapability RecordFileSystem::Capability(base::UnguessableToken id,
                                               StorePurpose purpose) {
  std::lock_guard lock(impl_->mutex);
  const auto found = impl_->records.find(id);
  return impl_->Admission() == FileStatus::kOk &&
                 found != impl_->records.end() && PersistentStoreTag(purpose) &&
                 found->second->profile_private == IsProfileStorePurpose(purpose)
             ? found->second->issuer->Issue(purpose) : RecordCapability();
}

RecordCapability RecordFileSystem::ProfileCapability(StorePurpose purpose) {
  return unlocked() && PersistentStoreTag(purpose) &&
                 IsProfileStorePurpose(purpose)
             ? profile_issuer_->Issue(purpose) : RecordCapability();
}

FileStatus RecordFileSystem::RecordKeyEnvelopePathForTesting(
    base::UnguessableToken id, base::FilePath* out) {
  std::lock_guard lock(impl_->mutex);
  auto status = impl_->Admission();
  if (status != FileStatus::kOk) {
    return status;
  }
  const auto found = impl_->records.find(id);
  if (found == impl_->records.end() || found->second->profile_private) {
    return FileStatus::kNotFound;
  }
  WipedBytes value;
  ObjectRef leaf;
  status = impl_->CatalogueTree().Get(impl_->catalogue,
      found->second->info.directory, &value.bytes, &leaf);
  if (status == FileStatus::kOk) {
    *out = impl_->catalogue_objects->path().AppendASCII(ObjectName(leaf.id));
  }
  return status;
}

FileStatus RecordFileSystem::DeleteRecord(base::UnguessableToken id,
                                            std::function<void()> teardown,
                                            RecordDeletion* result) {
  return DeleteRecordWithSettings(id, {}, std::move(teardown), result);
}

FileStatus RecordFileSystem::ReplaceSettings(
    base::span<const SettingsReplacement> replacements) {
  std::lock_guard lock(impl_->mutex);
  auto status = impl_->Admission();
  Impl::Record* at = nullptr;
  if (status == FileStatus::kOk) status = impl_->StageSettings(replacements, &at);
  if (status != FileStatus::kOk) return impl_->Observe(status, at);
  if (replacements.empty()) return FileStatus::kOk;
  // A failed publication must not leave a native client able to publish the
  // staged transaction later while believing that replacement was refused.
  return impl_->Commit(/*retiring_key=*/false, FileStatus::kCommitUncertain);
}

FileStatus RecordFileSystem::DeleteRecordWithSettings(
    base::UnguessableToken id,
    base::span<const SettingsReplacement> replacements,
    std::function<void()> teardown,
    RecordDeletion* result) {
  base::UnguessableToken ticket;
  const auto status = RetireRecordWithSettings(id, replacements, &ticket);
  if (status != FileStatus::kOk) return status;
  if (teardown) teardown();
  return FinishRecordDeletion(ticket, result);
}

FileStatus RecordFileSystem::RetireRecordWithSettings(
    base::UnguessableToken id, base::span<const SettingsReplacement> replacements,
    base::UnguessableToken* ticket, std::optional<int64_t> unchanged_visit) {
  if (!ticket) return FileStatus::kInvalid;
  // Stores that write without a pause must not keep a deletion waiting.
  std::lock_guard lock(impl_->mutex.urgent());
  auto status = impl_->Admission();
  if (status != FileStatus::kOk) {
    return status;
  }
  const auto found = impl_->records.find(id);
  if (found == impl_->records.end()) {
    return FileStatus::kNotFound;
  }
  if (found->second->profile_private) {
    return FileStatus::kDenied;
  }
  // Selection and publication can race a qualifying visit. The shared commit
  // barrier, not a timer's earlier snapshot, decides which operation won.
  if (unchanged_visit && found->second->info.last_visit_us != *unchanged_visit)
    return FileStatus::kBusy;
  Impl::Record* at = nullptr;
  status = impl_->StageSettings(replacements, &at, id);
  if (status != FileStatus::kOk) return impl_->Observe(status, at);
  auto record = std::move(found->second);
  const auto directory = record->info.directory;
  impl_->records.erase(found);
  impl_->deleting.insert(directory);
  ObjectRef next;
  {
    ObjectUpdate update(*impl_->catalogue_objects);
    status = impl_->CatalogueTree().Erase(impl_->catalogue, directory, &next,
                                          &update);
    if (status == FileStatus::kOk) {
      impl_->catalogue = next;
      update.Accept();
    }
  }
  if (status == FileStatus::kOk) {
    status = impl_->Commit(/*retiring_key=*/true, FileStatus::kCommitUncertain);
  }
  // All in-flight operations were serialized before this transaction; blocked
  // operations recheck admission after this revoke, including detached files.
  record->Wipe();
  if (status != FileStatus::kOk) {
    // No deletion acknowledgement or callback: old key-bearing pages may still
    // exist. Fail closed until reopen instead of reintroducing a revoked key.
    return impl_->Observe(FileStatus::kCommitUncertain);
  }
  *ticket = base::UnguessableToken::Create();
  impl_->pending_deletions.emplace(*ticket, directory);
  return FileStatus::kOk;
}

FileStatus RecordFileSystem::RetireSiteWithoutRecord(
    const GURL& url, const url::Origin& origin,
    base::span<const SettingsReplacement> replacements, base::UnguessableToken* ticket) {
  if (!ticket) return FileStatus::kInvalid;
  std::lock_guard lock(impl_->mutex.urgent());
  auto status = impl_->Admission();
  if (status != FileStatus::kOk) return status;
  const auto domain = RecordDomainForPrincipal(url, origin);
  if (domain.empty()) return FileStatus::kInvalid;
  const auto directory = KeyedName(impl_->lookup_key, base::as_byte_span(domain));
  if (impl_->deleting.contains(directory)) return FileStatus::kBusy;
  for (const auto& [id, record] : impl_->records)
    if (record->info.directory == directory) return FileStatus::kExists;
  Impl::Record* at = nullptr;
  status = impl_->StageSettings(replacements, &at);
  if (status != FileStatus::kOk) return impl_->Observe(status, at);
  if (!replacements.empty()) {
    status = impl_->Commit(/*retiring_key=*/false, FileStatus::kCommitUncertain);
    if (status != FileStatus::kOk) return status;
  }
  impl_->deleting.insert(directory);
  *ticket = base::UnguessableToken::Create();
  impl_->pending_deletions.emplace(*ticket, directory);
  return FileStatus::kOk;
}

FileStatus RecordFileSystem::FinishRecordDeletion(base::UnguessableToken ticket,
                                                  RecordDeletion* result) {
  if (!result) return FileStatus::kInvalid;
  std::lock_guard lock(impl_->mutex);
  const auto found = impl_->pending_deletions.find(ticket);
  if (found == impl_->pending_deletions.end()) return FileStatus::kNotFound;
  const auto directory = found->second;
  const auto status = impl_->open ? impl_->root->RemoveChild(directory) : FileStatus::kIo;
  impl_->pending_deletions.erase(found);
  impl_->deleting.erase(directory);
  *result = status == FileStatus::kOk ? RecordDeletion::kDeleted
                                     : RecordDeletion::kDeletedFilesPending;
  // Also for something in there that is none of ours: the key is gone, and nobody
  // else is concerned. The files stay until an unlock can remove them.
  return FileStatus::kOk;
}

FileStatus RecordFileSystem::OpenFile(const RecordCapability& cap,
                                       StorePurpose purpose,
                                       std::string_view path, RecordOpen mode,
                                       std::shared_ptr<RecordFile>* out) {
  std::shared_ptr<RecordFile> opened;
  FileStatus status;
  {
    const StoreCall lock(impl_->mutex, purpose);
    Impl::Record* record = nullptr;
    bool only_derived = false;
    status = impl_->OpenNative(cap, purpose, path, mode, weak_from_this(), &opened, &record,
                               &only_derived);
    if (!only_derived) status = impl_->Observe(status, record);
  }
  // Replacing a caller-owned handle can run its destructor and native Close.
  // Transfer ownership only after releasing the commit barrier, just like
  // deletion teardown; no native resource finalizer runs under this mutex.
  if (status == FileStatus::kOk) {
    *out = std::move(opened);
  }
  return status;
}

FileStatus RecordFileSystem::Stat(const RecordCapability& cap,
                                   StorePurpose purpose, std::string_view path,
                                   RecordFileInfo* out) {
  const StoreCall lock(impl_->mutex, purpose);
  Impl::Record* record = nullptr;
  auto status = impl_->Check(cap, purpose, StorageAccess::kReadRecordFiles,
                              &record);
  if (status != FileStatus::kOk) {
    return status;
  }
  if (path.empty() || path == ".") {
    *out = RecordFileInfo{};
    out->directory = true;
    return FileStatus::kOk;
  }
  NamespaceEntry entry;
  status = impl_->Parent(*record, PersistentStoreTag(purpose), path,
                           &entry.parent, &entry.name);
  if (status == FileStatus::kOk) {
    status = impl_->GetEntry(*record, PersistentStoreTag(purpose), entry.parent,
                               entry.name, &entry);
  }
  if (status == FileStatus::kOk) {
    *out = impl_->Info(*record, entry);
  }
  return impl_->Observe(status, record);
}

FileStatus RecordFileSystem::List(const RecordCapability& cap,
                                   StorePurpose purpose, std::string_view path,
                                   std::vector<RecordDirectoryEntry>* out) {
  std::lock_guard lock(impl_->mutex);
  Impl::Record* record = nullptr;
  auto status = impl_->Check(cap, purpose, StorageAccess::kReadRecordFiles,
                              &record);
  if (status != FileStatus::kOk) {
    return status;
  }
  ObjectId parent{};
  const auto tag = PersistentStoreTag(purpose);
  if (!path.empty() && path != ".") {
    NamespaceEntry entry;
    status = impl_->Parent(*record, tag, path, &entry.parent, &entry.name);
    if (status == FileStatus::kOk) {
      status = impl_->GetEntry(*record, tag, entry.parent, entry.name, &entry);
    }
    if (status != FileStatus::kOk) {
      return impl_->Observe(status, record);
    }
    if (!entry.directory) {
      return FileStatus::kNotDirectory;
    }
    parent = entry.root.file_id;
  }
  out->clear();
  status = impl_->VisitEntries(*record,
      [&](const ObjectId&, const NamespaceEntry& entry) {
        if (entry.purpose == tag && entry.parent == parent) {
          out->push_back({entry.name, impl_->Info(*record, entry)});
        }
        return FileStatus::kOk;
      });
  if (status != FileStatus::kOk) {
    out->clear();
  }
  return impl_->Observe(status, record);
}

FileStatus RecordFileSystem::CreateDirectory(const RecordCapability& cap,
                                              StorePurpose purpose,
                                              std::string_view path,
                                              bool recursive) {
  std::lock_guard lock(impl_->mutex);
  Impl::Record* record = nullptr;
  auto status = impl_->Check(cap, purpose, StorageAccess::kWriteRecordFiles,
                              &record);
  if (status != FileStatus::kOk) {
    return status;
  }
  std::vector<std::string> parts;
  status = Components(path, &parts);
  if (status != FileStatus::kOk || parts.empty()) {
    return status;
  }
  ObjectId parent{};
  const auto tag = PersistentStoreTag(purpose);
  auto names = record->names;
  ObjectUpdate update(*record->objects);
  for (size_t i = 0; i < parts.size(); ++i) {
    NamespaceEntry entry;
    // Resolve against the staged root while constructing a directory chain.
    const auto old = record->names;
    record->names = names;
    status = impl_->GetEntry(*record, tag, parent, base::span(parts)[i], &entry);
    record->names = old;
    if (status == FileStatus::kOk) {
      if (!entry.directory) {
        return FileStatus::kNotDirectory;
      }
    } else if (status == FileStatus::kNotFound) {
      if (!recursive && i + 1 != parts.size()) {
        return status;
      }
      status = impl_->CheckRoom(*record, purpose, 0);
      if (status != FileStatus::kOk) {
        return status;
      }
      entry.purpose = tag;
      entry.parent = parent;
      entry.name = base::span(parts)[i];
      entry.directory = true;
      entry.modified_us = NowMicros();
      status = RandomId(&entry.root.file_id);
      if (status == FileStatus::kOk) {
        status = impl_->PutEntry(*record, entry, &names, &update);
      }
      if (status != FileStatus::kOk) {
        return impl_->Observe(status, record);
      }
    } else {
      return impl_->Observe(status, record);
    }
    parent = entry.root.file_id;
  }
  status = impl_->AcceptNames(*record, names, &update);
  return impl_->Observe(status == FileStatus::kOk ? impl_->Commit() : status, record);
}

FileStatus RecordFileSystem::Remove(const RecordCapability& cap,
                                     StorePurpose purpose,
                                     std::string_view path, bool recursive) {
  const StoreCall lock(impl_->mutex, purpose);
  Impl::Record* record = nullptr;
  auto status = impl_->Check(cap, purpose, StorageAccess::kWriteRecordFiles,
                              &record);
  if (status != FileStatus::kOk) {
    return status;
  }
  const auto tag = PersistentStoreTag(purpose);
  NamespaceEntry target;
  status = impl_->Parent(*record, tag, path, &target.parent, &target.name);
  if (status == FileStatus::kOk) {
    status = impl_->GetEntry(*record, tag, target.parent, target.name, &target);
  }
  if (status != FileStatus::kOk) {
    return impl_->Observe(status, record);
  }
  std::map<ObjectId, NamespaceEntry> removed;
  removed.emplace(impl_->NameKey(*record, tag, target.parent, target.name),
                  target);
  std::set<ObjectId> parents;
  if (target.directory) {
    parents.insert(target.root.file_id);
    size_t previous = 0;
    do {
      previous = removed.size();
      status = impl_->VisitEntries(*record,
          [&](const ObjectId& key, const NamespaceEntry& entry) {
            if (entry.purpose == tag && parents.contains(entry.parent)) {
              removed.emplace(key, entry);
              if (entry.directory) {
                parents.insert(entry.root.file_id);
              }
            }
            return FileStatus::kOk;
          });
      if (status != FileStatus::kOk) {
        return impl_->Observe(status, record);
      }
      if (!recursive && removed.size() > 1) {
        return FileStatus::kNotEmpty;
      }
    } while (removed.size() != previous);
  }
  auto names = record->names;
  ObjectUpdate update(*record->objects);
  for (const auto& [key, entry] : removed) {
    ObjectRef next;
    status = impl_->Names(*record).Erase(names, key, &next, &update);
    if (status != FileStatus::kOk) {
      return impl_->Observe(status, record);
    }
    names = next;
  }
  status = impl_->AcceptNames(*record, names, &update);
  if (status != FileStatus::kOk) {
    return impl_->Observe(status, record);
  }
  for (const auto& [key, entry] : removed) {
    impl_->Detach(*record, entry);
  }
  return impl_->Observe(impl_->Commit(), record);
}

FileStatus RecordFileSystem::Rename(const RecordCapability& cap,
                                     StorePurpose purpose,
                                     std::string_view from,
                                     std::string_view to) {
  std::lock_guard lock(impl_->mutex);
  Impl::Record* record = nullptr;
  auto status = impl_->Check(cap, purpose, StorageAccess::kWriteRecordFiles,
                              &record);
  if (status != FileStatus::kOk) {
    return status;
  }
  const auto tag = PersistentStoreTag(purpose);
  NamespaceEntry source;
  NamespaceEntry target;
  status = impl_->Parent(*record, tag, from, &source.parent, &source.name);
  if (status == FileStatus::kOk) {
    status = impl_->GetEntry(*record, tag, source.parent, source.name, &source);
  }
  std::vector<ObjectId> ancestors;
  if (status == FileStatus::kOk) {
    status = impl_->Parent(*record, tag, to, &target.parent, &target.name,
                             &ancestors);
  }
  if (status != FileStatus::kOk) {
    return impl_->Observe(status, record);
  }
  if (source.parent == target.parent && source.name == target.name) {
    return FileStatus::kOk;
  }
  if (source.directory && std::ranges::find(ancestors, source.root.file_id) !=
                              ancestors.end()) {
    return FileStatus::kInvalid;
  }
  NamespaceEntry replaced;
  status = impl_->GetEntry(*record, tag, target.parent, target.name, &replaced);
  const bool replacing = status == FileStatus::kOk;
  if (replacing) {
    if (source.directory != replaced.directory) {
      return replaced.directory ? FileStatus::kIsDirectory
                                 : FileStatus::kNotDirectory;
    }
    if (replaced.directory) {
      bool empty = true;
      status = impl_->VisitEntries(*record,
          [&](const ObjectId&, const NamespaceEntry& entry) {
            empty &= entry.purpose != tag || entry.parent != replaced.root.file_id;
            return FileStatus::kOk;
          });
      if (status != FileStatus::kOk || !empty) {
        return status == FileStatus::kOk ? FileStatus::kNotEmpty
                                         : impl_->Observe(status, record);
      }
    }
  } else if (status != FileStatus::kNotFound) {
    return impl_->Observe(status, record);
  }
  auto names = record->names;
  ObjectRef next;
  ObjectUpdate update(*record->objects);
  status = impl_->Names(*record).Erase(names,
      impl_->NameKey(*record, tag, source.parent, source.name), &next, &update);
  if (status != FileStatus::kOk) {
    return impl_->Observe(status, record);
  }
  source.parent = target.parent;
  source.name = target.name;
  status = impl_->PutEntry(*record, source, &next, &update);
  if (status != FileStatus::kOk) {
    return impl_->Observe(status, record);
  }
  status = impl_->AcceptNames(*record, next, &update);
  if (status != FileStatus::kOk) {
    return impl_->Observe(status, record);
  }
  const auto live = record->files.find(source.root.file_id);
  if (live != record->files.end()) {
    live->second->entry.parent = target.parent;
    live->second->entry.name = target.name;
  }
  if (replacing) {
    impl_->Detach(*record, replaced);
  }
  return impl_->Observe(impl_->Commit(), record);
}

void RecordFileSystem::SetFaultForTesting(FileFault fault) {
  std::lock_guard lock(impl_->mutex);
  impl_->fault = std::move(fault);
  if (impl_->root) {
    impl_->root->SetFaultForTesting(impl_->fault);
    impl_->catalogue_objects->SetFaultForTesting(impl_->fault);
    impl_->ForEachDirectory([this](ObjectDirectory& objects) {
      objects.SetFaultForTesting(impl_->fault);
    });
  }
}

void RecordFileSystem::SetReadFaultForTesting(ReadFault fault) {
  std::lock_guard lock(impl_->mutex);
  impl_->root->SetReadFaultForTesting(fault);
  impl_->catalogue_objects->SetReadFaultForTesting(fault);
  impl_->ForEachDirectory([&](ObjectDirectory& objects) {
    objects.SetReadFaultForTesting(fault);
  });
}

void RecordFileSystem::SetFreeSpaceForTesting(std::function<DiskSpace()> space) {
  std::lock_guard lock(impl_->mutex);
  impl_->free_space = std::move(space);
}

void RecordFileSystem::SetStagingLimitForTesting(size_t bytes) {
  std::lock_guard lock(impl_->mutex);
  impl_->staging_limit = bytes;
  impl_->catalogue_objects->SetStagingLimitForTesting(bytes);
  impl_->ForEachDirectory([&](ObjectDirectory& objects) {
    objects.SetStagingLimitForTesting(bytes);
  });
}

size_t RecordFileSystem::StagedBytesForTesting() const {
  std::lock_guard lock(impl_->mutex);
  size_t bytes =
      impl_->catalogue_objects ? impl_->catalogue_objects->staged_bytes() : 0;
  impl_->ForEachDirectory([&](ObjectDirectory& objects) {
    bytes += objects.staged_bytes();
  });
  return bytes;
}

size_t RecordFileSystem::WaitingForTesting() const {
  return impl_->mutex.waiting();
}

uint64_t RecordFileSystem::OvertakenForTesting() const {
  return impl_->mutex.overtaken();
}

bool RecordFileSystem::LockRequestedForTesting() const {
  return impl_->locking;
}

bool RecordFileSystem::KeysClearedForTesting() const {
  std::lock_guard lock(impl_->mutex);
  const auto zero = [](const SecretKey& key) {
    return std::ranges::all_of(key.bytes(), [](uint8_t b) { return b == 0; });
  };
  if (!zero(impl_->profile_key) || !zero(impl_->lookup_key) ||
      !zero(impl_->catalogue_key) || !zero(impl_->wrapping_key)) {
    return false;
  }
  for (const auto& [id, record] : impl_->records) {
    if (!zero(record->key) || !zero(record->namespace_key) ||
        !zero(record->naming_key)) {
      return false;
    }
  }
  return true;
}

bool IsDerivedFile(StorePurpose purpose, std::string_view path) {
  return purpose == StorePurpose::kProfileCustomFilters && path.starts_with("adblock-dat-");
}

RecordFile::RecordFile(std::weak_ptr<RecordFileSystem> owner,
                         RecordCapability capability, StorePurpose purpose,
                         std::shared_ptr<RecordFileState> state)
    : owner_(std::move(owner)), capability_(std::move(capability)),
      purpose_(purpose), state_(std::move(state)) {}
RecordFile::~RecordFile() {
  Close();
}

FileStatus RecordFile::Read(uint64_t offset, base::span<uint8_t> bytes,
                            size_t* read) {
  *read = 0;
  std::ranges::fill(bytes, 0);
  const auto owner = owner_.lock();
  if (!owner) {
    return FileStatus::kDenied;
  }
  const StoreCall lock(owner->impl_->mutex, purpose_);
  RecordFileSystem::Impl::Record* record = nullptr;
  auto status = owner->impl_->CheckHandle(*this, StorageAccess::kReadRecordFiles,
                                          &record);
  if (status == FileStatus::kOk) status = owner->impl_->FlushAppend(*record, *state_);
  if (status == FileStatus::kOk) {
    status = state_->contents->Read(offset, bytes, read);
    if (status == FileStatus::kIntegrity && IsDerivedFile(purpose_, state_->entry.name)) return status;
  }
  return owner->impl_->Observe(status, record);
}

FileStatus RecordFile::Write(uint64_t offset, base::span<const uint8_t> bytes,
                             RecordRoom room) {
  const auto owner = owner_.lock();
  if (!owner) {
    return FileStatus::kDenied;
  }
  const StoreCall lock(owner->impl_->mutex, purpose_);
  RecordFileSystem::Impl::Record* record = nullptr;
  auto status = owner->impl_->CheckHandle(*this, StorageAccess::kWriteRecordFiles,
                                          &record);
  if (status == FileStatus::kOk && room == RecordRoom::kAsk) {
    status = owner->impl_->CheckRoomToAdd(*record, purpose_, *state_, bytes.size());
  }
  if (status == FileStatus::kOk) status = owner->impl_->FlushAppend(*record, *state_);
  if (status == FileStatus::kOk) {
    status = state_->contents->Write(offset, bytes);
    if (status == FileStatus::kOk && !bytes.empty()) {
      state_->dirty = true;
      state_->entry.modified_us = NowMicros();
    }
  }
  return owner->impl_->Observe(status, record);
}

void RecordFile::HoldRoom(uint64_t bytes) {
  // Not behind the barrier: SQLite changes this with every journal write.
  state_->held_bytes = bytes;
}

FileStatus RecordFile::AppendBuffered(base::span<const uint8_t> bytes) {
  const auto owner = owner_.lock();
  if (!owner) return FileStatus::kDenied;
  const StoreCall lock(owner->impl_->mutex, purpose_);
  RecordFileSystem::Impl::Record* record = nullptr;
  auto status = owner->impl_->CheckHandle(*this, StorageAccess::kWriteRecordFiles, &record);
  if (status != FileStatus::kOk) return status;
  auto& pending = state_->pending_append;
  const uint64_t length = state_->contents->root().length + pending.size();
  if (bytes.size() > EncryptedFileContents::kMaxLength - length) return FileStatus::kInvalid;
  status = owner->impl_->CheckRoomToAdd(*record, purpose_, *state_, bytes.size());
  if (status != FileStatus::kOk || bytes.empty()) return status;
  constexpr size_t kLimit = 32768;
  const size_t total = pending.size() + bytes.size();
  // Full pieces go to the file in one write, which changes nothing if it fails.
  // The rest fits into the buffer, and that cannot fail.
  if (const size_t full = total - total % kLimit) {
    auto content = bytes.first(full - pending.size());
    bytes = bytes.subspan(content.size());
    WipedBytes joined;
    if (!pending.empty()) {
      joined.bytes.reserve(full);
      joined.bytes.insert(joined.bytes.end(), pending.begin(), pending.end());
      joined.bytes.insert(joined.bytes.end(), content.begin(), content.end());
      content = joined.bytes;
    }
    status = state_->contents->Write(state_->contents->root().length, content);
    if (status != FileStatus::kOk) return owner->impl_->Observe(status, record);
    Cleanse(pending);
    pending.clear();
  }
  pending.reserve(kLimit);  // Never reallocate uncleansed data.
  pending.insert(pending.end(), bytes.begin(), bytes.end());
  state_->dirty = true;
  state_->entry.modified_us = NowMicros();
  return FileStatus::kOk;
}

FileStatus RecordFile::FlushBuffered() {
  const auto owner = owner_.lock();
  if (!owner) return FileStatus::kDenied;
  const StoreCall lock(owner->impl_->mutex, purpose_);
  RecordFileSystem::Impl::Record* record = nullptr;
  auto status = owner->impl_->CheckHandle(*this, StorageAccess::kWriteRecordFiles, &record);
  if (status == FileStatus::kOk) status = owner->impl_->FlushAppend(*record, *state_);
  return owner->impl_->Observe(status, record);
}

FileStatus RecordFile::SetLength(uint64_t length) {
  const auto owner = owner_.lock();
  if (!owner) {
    return FileStatus::kDenied;
  }
  const StoreCall lock(owner->impl_->mutex, purpose_);
  RecordFileSystem::Impl::Record* record = nullptr;
  auto status = owner->impl_->CheckHandle(*this, StorageAccess::kWriteRecordFiles,
                                          &record);
  if (status == FileStatus::kOk) status = owner->impl_->FlushAppend(*record, *state_);
  if (status == FileStatus::kOk) {
    status = state_->contents->SetLength(length);
    if (status == FileStatus::kOk) {
      state_->dirty = true;
      state_->entry.modified_us = NowMicros();
    }
  }
  return owner->impl_->Observe(status, record);
}

FileStatus RecordFile::GetInfo(RecordFileInfo* out) {
  const auto owner = owner_.lock();
  if (!owner) {
    return FileStatus::kDenied;
  }
  const StoreCall lock(owner->impl_->mutex, purpose_);
  RecordFileSystem::Impl::Record* record = nullptr;
  const auto status = owner->impl_->CheckHandle(*this,
      StorageAccess::kReadRecordFiles, &record);
  if (status == FileStatus::kOk) {
    *out = EntryInfo(state_->entry);
    out->length = state_->contents->root().length + state_->pending_append.size();
  }
  return status;
}

FileStatus RecordFile::Sync() {
  const auto owner = owner_.lock();
  if (!owner) {
    return FileStatus::kDenied;
  }
  const auto before = owner->impl_->mutex.completed();
  const StoreCall lock(owner->impl_->mutex, purpose_);
  RecordFileSystem::Impl::Record* record = nullptr;
  const auto status = owner->impl_->CheckHandle(*this,
      StorageAccess::kWriteRecordFiles, &record);
  return status == FileStatus::kOk
             ? owner->impl_->Observe(owner->impl_->CommitSince(before), record)
             : status;
}

/// Close clean handles under read admission; dirty linked handles still require writable commit.
FileStatus RecordFile::Close() {
  const auto owner = owner_.lock();
  if (!owner) {
    return FileStatus::kDenied;
  }
  const StoreCall lock(owner->impl_->mutex, purpose_);
  if (closed_) {
    return FileStatus::kOk;
  }
  RecordFileSystem::Impl::Record* record = nullptr;
  auto status = owner->impl_->CheckHandle(*this, StorageAccess::kReadRecordFiles,
                                          &record);
  closed_ = true;
  state_->locks.erase(this);
  --state_->handles;
  if (record && record->info.damaged && state_->handles == 0) {
    record->files.erase(state_->contents->root().file_id);
  }
  if (status == FileStatus::kOk && state_->dirty && state_->linked) {
    status = owner->impl_->Check(capability_, purpose_, StorageAccess::kWriteRecordFiles, &record);
    if (status == FileStatus::kOk) status = owner->impl_->Commit();
  }
  if (status == FileStatus::kOk && state_->handles == 0 &&
      (!state_->dirty || !state_->linked)) {
    if (!state_->linked) {
      std::set<ObjectId> objects;
      const auto listed = state_->contents->Reachable(&objects);
      owner->impl_->RetireContents(*record, listed, objects);
    }
    Cleanse(state_->pending_append);
    state_->pending_append.clear();
    state_->contents->Revoke();
    record->files.erase(state_->contents->root().file_id);
  }
  return owner->impl_->Observe(status, record);
}

FileStatus RecordFile::Lock(RecordFileLock requested) {
  const auto owner = owner_.lock();
  if (!owner) {
    return FileStatus::kDenied;
  }
  const StoreCall lock(owner->impl_->mutex, purpose_);
  RecordFileSystem::Impl::Record* record = nullptr;
  const auto status = owner->impl_->CheckHandle(*this,
      StorageAccess::kReadRecordFiles, &record);
  if (status != FileStatus::kOk) {
    return status;
  }
  auto& own = state_->locks[this];
  if (requested < own || requested == RecordFileLock::kNone) {
    return FileStatus::kInvalid;
  }
  for (const auto& [handle, held] : state_->locks) {
    if (handle == this || held == RecordFileLock::kNone) {
      continue;
    }
    if ((requested == RecordFileLock::kShared && held >= RecordFileLock::kPending) ||
        (requested >= RecordFileLock::kReserved && held >= RecordFileLock::kReserved)) {
      return FileStatus::kBusy;
    }
  }
  if (requested == RecordFileLock::kExclusive &&
      std::ranges::any_of(state_->locks, [&](const auto& entry) {
        return entry.first != this && entry.second != RecordFileLock::kNone;
      })) {
    own = RecordFileLock::kPending;
    return FileStatus::kBusy;
  }
  own = requested;
  return FileStatus::kOk;
}

FileStatus RecordFile::Unlock(RecordFileLock requested) {
  const auto owner = owner_.lock();
  if (!owner) {
    return FileStatus::kDenied;
  }
  const StoreCall lock(owner->impl_->mutex, purpose_);
  RecordFileSystem::Impl::Record* record = nullptr;
  const auto status = owner->impl_->CheckHandle(*this,
      StorageAccess::kReadRecordFiles, &record);
  if (status != FileStatus::kOk) {
    return status;
  }
  auto& held = state_->locks[this];
  if (requested > held || requested > RecordFileLock::kShared) {
    return FileStatus::kInvalid;
  }
  held = requested;
  return FileStatus::kOk;
}

FileStatus RecordFile::HasReservedLock(bool* out) {
  const auto owner = owner_.lock();
  if (!owner) {
    return FileStatus::kDenied;
  }
  const StoreCall lock(owner->impl_->mutex, purpose_);
  RecordFileSystem::Impl::Record* record = nullptr;
  const auto status = owner->impl_->CheckHandle(*this,
      StorageAccess::kReadRecordFiles, &record);
  if (status == FileStatus::kOk) {
    *out = std::ranges::any_of(state_->locks, [](const auto& entry) {
      return entry.second >= RecordFileLock::kReserved;
    });
  }
  return status;
}

bool RecordFile::KeysClearedForTesting() const {
  const auto owner = owner_.lock();
  if (owner) {
    std::lock_guard lock(owner->impl_->mutex);
    return state_->contents->KeysClearedForTesting() && state_->pending_append.empty();
  }
  return state_->contents->KeysClearedForTesting() && state_->pending_append.empty();
}

FileStatus RecordFile::GetLock(RecordFileLock* out) {
  const auto owner = owner_.lock();
  if (!owner) return FileStatus::kDenied;
  const StoreCall lock(owner->impl_->mutex, purpose_);
  RecordFileSystem::Impl::Record* record = nullptr;
  const auto status = owner->impl_->CheckHandle(*this,
      StorageAccess::kReadRecordFiles, &record);
  if (status == FileStatus::kOk) {
    const auto found = state_->locks.find(this);
    *out = found == state_->locks.end() ? RecordFileLock::kNone : found->second;
  }
  return status;
}

}  // namespace alloy::site_records
