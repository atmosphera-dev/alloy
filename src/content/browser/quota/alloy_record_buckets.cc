// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "content/browser/quota/alloy_record_buckets.h"

#include <algorithm>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "base/files/file_path.h"
#include "base/functional/function_ref.h"
#include "base/no_destructor.h"
#include "base/pickle.h"
#include "base/strings/string_number_conversions.h"
#include "base/synchronization/lock.h"
#include "brave/alloy/site_records/record_capability.h"
#include "brave/alloy/site_records/record_stores.h"
#include "content/browser/alloy_record_stores.h"
#include "content/browser/storage_partition_impl.h"
#include "content/public/browser/browser_context.h"
#include "third_party/blink/public/common/storage_key/storage_key.h"

namespace content {
namespace {
namespace sr = alloy::site_records;
using Row = storage::AlloyBucketRecords::Row;
using Rows = std::vector<Row>;

constexpr char kFile[] = "buckets";
constexpr char kNewFile[] = "buckets.new";
constexpr int kFormat = 1;
// Far above what one site may create, and small enough to read at once.
constexpr uint64_t kMaxBytes = 16 * 1024 * 1024;

base::Pickle Encode(const Rows& rows) {
  base::Pickle out;
  out.WriteInt(kFormat);
  out.WriteUInt32(rows.size());
  for (const auto& row : rows) {
    out.WriteInt64(row.id);
    out.WriteString(row.storage_key.Serialize());
    out.WriteString(row.name);
    out.WriteInt(row.use_count);
    for (const auto time : {row.last_accessed, row.last_modified, row.expiration})
      out.WriteInt64(time.ToDeltaSinceWindowsEpoch().InMicroseconds());
    out.WriteInt64(row.quota);
    out.WriteBool(row.persistent);
    out.WriteInt(row.durability);
  }
  return out;
}

bool Decode(base::span<const uint8_t> bytes, Rows* out) {
  const auto pickle = base::Pickle::WithUnownedBuffer(bytes);
  base::PickleIterator in(pickle);
  int format = 0;
  uint32_t count = 0;
  if (!in.ReadInt(&format) || format != kFormat || !in.ReadUInt32(&count)) return false;
  Rows rows;
  for (uint32_t i = 0; i < count; ++i) {
    Row row;
    std::string key;
    if (!in.ReadInt64(&row.id) || !in.ReadString(&key) || !in.ReadString(&row.name) ||
        !in.ReadInt(&row.use_count)) return false;
    for (auto* time : {&row.last_accessed, &row.last_modified, &row.expiration}) {
      int64_t micros = 0;
      if (!in.ReadInt64(&micros)) return false;
      *time = base::Time::FromDeltaSinceWindowsEpoch(base::Microseconds(micros));
    }
    if (!in.ReadInt64(&row.quota) || !in.ReadBool(&row.persistent) || !in.ReadInt(&row.durability))
      return false;
    const auto parsed = blink::StorageKey::Deserialize(key);
    if (!parsed || row.id <= 0) return false;
    row.storage_key = *parsed;
    rows.push_back(std::move(row));
  }
  *out = std::move(rows);
  return in.ReachedEnd();
}

// Two contexts of one profile can overlap while the older one closes. Whoever
// reads a list to decide something holds the lock until that is done.
struct SharedLists {
  base::Lock lock;
  // Ids are random and never used again.
  std::set<int64_t> removed;
};
SharedLists& Lists() {
  static base::NoDestructor<SharedLists> lists;
  return *lists;
}

class RecordBuckets final : public storage::AlloyBucketRecords {
 public:
  RecordBuckets(scoped_refptr<sr::RecordStores> stores,
                scoped_refptr<storage::SpecialStoragePolicy> policy)
      : stores_(std::move(stores)), policy_(std::move(policy)) {}

  bool HasRecord(const blink::StorageKey& key) const override {
    return AlloyRecordOriginForStorageKey(key).has_value();
  }
  bool Keeps(const blink::StorageKey& key) const override {
    return HasRecord(key) && !(policy_ && policy_->IsStorageSessionOnly(key.origin().GetURL()));
  }

  bool Load(Rows* out) override {
    std::vector<sr::RecordInfo> records;
    auto status = files().ListRecords(&records);
    Rows all;
    for (const auto& record : records) {
      if (status != sr::FileStatus::kOk) break;
      status = LoadSite(record, &all);
      // The site was deleted since the list was made.
      if (sr::IsAdmissionRefusal(status) && files().unlocked()) status = sr::FileStatus::kOk;
      // Nobody asks for the buckets of a damaged one: its pages end, and it gets no new
      // ones before it is deleted.
      if (stores_->IsDamageOfSite(status)) {
        stores_->ReportError(status, record.id);
        status = sr::FileStatus::kOk;
      }
    }
    if (!Succeeded(status)) return false;
    *out = std::move(all);
    return true;
  }

  bool Create(Row* row) override {
    return Change(row->storage_key, true, [&](Rows& rows) {
      const auto old = std::ranges::find_if(rows, [&](const Row& other) {
        return other.storage_key == row->storage_key && other.name == row->name;
      });
      const bool added = old == rows.end();
      if (!added) {
        *row = *old;
      } else {
        rows.push_back(*row);
      }
      // The same bucket can come back after a time as session-only.
      Lists().removed.erase(row->id);
      return added;
    }) == sr::FileStatus::kOk;
  }

  bool Update(const blink::StorageKey& key, int64_t id,
              base::FunctionRef<void(Row&)> change) override {
    bool found = false;
    const auto status = Change(key, false, [&](Rows& rows) {
      const auto row = std::ranges::find(rows, id, &Row::id);
      found = row != rows.end();
      if (found) change(*row);
      return found;
    });
    return status == sr::FileStatus::kOk && found;
  }

  bool UpdateTimes(const Rows& changed) override {
    std::map<std::string, Rows> sites;
    for (const auto& row : changed) sites[Domain(row.storage_key)].push_back(row);
    bool saved = true;
    Files unpublished;
    for (const auto& [site, updates] : sites) {
      const auto status = Change(updates.front().storage_key, false, [&](Rows& rows) {
        bool found = false;
        for (const auto& update : updates) {
          const auto old = std::ranges::find(rows, update.id, &Row::id);
          if (old == rows.end()) continue;
          old->last_accessed = std::max(old->last_accessed, update.last_accessed);
          old->last_modified = std::max(old->last_modified, update.last_modified);
          old->use_count = std::max(old->use_count, update.use_count);
          found = true;
        }
        return found;
      }, 0, &unpublished);
      saved = saved && status == sr::FileStatus::kOk;
    }
    // One for all sites. The files are still open, because closing a changed one
    // would publish it.
    return (unpublished.empty() || Succeeded(files().Sync())) && saved;
  }

  bool Remove(const blink::StorageKey& key, int64_t id) override {
    if (Change(key, false, [&](Rows& rows) {
          return std::erase_if(rows, [&](const Row& row) { return row.id == id; }) != 0;
        }, id) == sr::FileStatus::kOk) return true;
    // Without a record, or while it is being deleted, the bucket is gone already.
    sr::RecordInfo record;
    const auto found = Resolve(key, false, &record);
    return found == sr::FileStatus::kNotFound || found == sr::FileStatus::kBusy;
  }

  bool WasRemoved(int64_t id) const override {
    base::AutoLock hold(Lists().lock);
    return Lists().removed.contains(id);
  }

 private:
  using Files = std::vector<std::shared_ptr<sr::RecordFile>>;

  sr::RecordFileSystem& files() const { return stores_->files(); }

  static std::string Domain(const blink::StorageKey& key) {
    return sr::RecordDomainForPrincipal(key.origin().GetURL(), key.origin());
  }

  // For work on the files of all sites. A fault there is one of the profile.
  bool Succeeded(sr::FileStatus status) const {
    stores_->ReportError(status, {});
    return status == sr::FileStatus::kOk;
  }

  sr::FileStatus Resolve(const blink::StorageKey& key, bool create, sr::RecordInfo* record) {
    const auto origin = AlloyRecordOriginForStorageKey(key);
    return origin ? files().ResolveRecord(origin->GetURL(), *origin, create, record)
                  : sr::FileStatus::kDenied;
  }

  // Appends the buckets of one site that are kept, and removes the others.
  sr::FileStatus LoadSite(const sr::RecordInfo& record, Rows* out) {
    base::AutoLock hold(Lists().lock);
    const auto list = files().Capability(record.id, sr::StorePurpose::kQuota);
    Rows rows;
    auto status = Read(list, &rows);
    if (status != sr::FileStatus::kOk) return status;
    for (const auto& row : rows) {
      const auto origin = AlloyRecordOriginForStorageKey(row.storage_key);
      if (!origin || sr::RecordDomainForPrincipal(origin->GetURL(), *origin) != record.domain)
        return sr::FileStatus::kIntegrity;
    }
    const bool changed = std::erase_if(rows,
        [&](const Row& row) { return !Keeps(row.storage_key); }) != 0;
    std::set<std::string> kept;
    for (const auto& row : rows) {
      kept.insert(base::NumberToString(row.id));
      Lists().removed.erase(row.id);
    }
    status = RemoveOtherDatabases(files().Capability(record.id, sr::StorePurpose::kIndexedDb), kept);
    if (status == sr::FileStatus::kOk && changed) status = Write(list, rows);
    if (status == sr::FileStatus::kOk) std::ranges::move(rows, std::back_inserter(*out));
    return status;
  }

  // Databases without a bucket that is kept: a session-only site's from before the
  // setting changed, or those of a bucket whose deletion was interrupted.
  sr::FileStatus RemoveOtherDatabases(const sr::RecordCapability& record,
                                      const std::set<std::string>& kept) {
    std::vector<sr::RecordDirectoryEntry> entries;
    auto status = files().List(record, sr::StorePurpose::kIndexedDb, "", &entries);
    for (const auto& entry : entries) {
      if (status != sr::FileStatus::kOk) break;
      if (!kept.contains(entry.name))
        status = files().Remove(record, sr::StorePurpose::kIndexedDb, entry.name, true);
    }
    return status == sr::FileStatus::kNotFound ? sr::FileStatus::kOk : status;
  }

  // An absent file means no buckets. Every other failure is one.
  sr::FileStatus Read(const sr::RecordCapability& record, Rows* rows) {
    std::shared_ptr<sr::RecordFile> file;
    auto status = files().OpenFile(record, sr::StorePurpose::kQuota, kFile, sr::RecordOpen::kOpen, &file);
    if (status == sr::FileStatus::kNotFound) return sr::FileStatus::kOk;
    sr::RecordFileInfo info;
    if (status == sr::FileStatus::kOk) status = file->GetInfo(&info);
    if (status == sr::FileStatus::kOk && info.length > kMaxBytes) status = sr::FileStatus::kIntegrity;
    if (status != sr::FileStatus::kOk) return status;
    std::vector<uint8_t> bytes(info.length);
    size_t read = 0;
    status = file->Read(0, bytes, &read);
    if (status != sr::FileStatus::kOk) return status;
    return read == bytes.size() && Decode(bytes, rows) ? sr::FileStatus::kOk
                                                       : sr::FileStatus::kIntegrity;
  }

  // The rename publishes the new list as a whole; before it the old one stays.
  sr::FileStatus Write(const sr::RecordCapability& record, const Rows& rows) {
    const auto data = Encode(rows);
    std::shared_ptr<sr::RecordFile> file;
    auto status = files().OpenFile(record, sr::StorePurpose::kQuota, kNewFile,
                                   sr::RecordOpen::kCreateOrTruncate, &file);
    if (status == sr::FileStatus::kOk) status = file->Write(0, base::as_byte_span(data));
    if (status == sr::FileStatus::kOk) status = file->Close();
    return status == sr::FileStatus::kOk
        ? files().Rename(record, sr::StorePurpose::kQuota, kNewFile, kFile) : status;
  }

  // For new values of the fields with a fixed width. One call writes the whole list,
  // so a publication for another store holds either the old one or the new one.
  sr::FileStatus WriteInPlace(const sr::RecordCapability& record, const Rows& rows,
                              Files* unpublished) {
    const auto data = Encode(rows);
    std::shared_ptr<sr::RecordFile> file;
    sr::RecordFileInfo info;
    auto status = files().OpenFile(record, sr::StorePurpose::kQuota, kFile, sr::RecordOpen::kOpen, &file);
    if (status == sr::FileStatus::kOk) status = file->GetInfo(&info);
    if (status != sr::FileStatus::kOk) return status;
    if (info.length != data.size()) return Write(record, rows);
    status = file->Write(0, base::as_byte_span(data));
    if (status == sr::FileStatus::kOk) unpublished->push_back(std::move(file));
    return status;
  }

  // Reads, changes and rewrites the list of one site. `change` returns false when
  // there is nothing to write. The whole list always comes from the record, so a
  // context that is still closing cannot overwrite what a newer one has added.
  // `removed` is an id that is gone once the list is written. With `unpublished` the
  // caller makes the change durable.
  sr::FileStatus Change(const blink::StorageKey& key, bool create,
                        base::FunctionRef<bool(Rows&)> change, int64_t removed = 0,
                        Files* unpublished = nullptr) {
    base::AutoLock hold(Lists().lock);
    sr::RecordInfo record;
    auto status = Resolve(key, create, &record);
    if (status == sr::FileStatus::kOk) {
      const auto capability = files().Capability(record.id, sr::StorePurpose::kQuota);
      Rows rows;
      status = Read(capability, &rows);
      if (status == sr::FileStatus::kOk && change(rows))
        status = unpublished ? WriteInPlace(capability, rows, unpublished) : Write(capability, rows);
      if (status == sr::FileStatus::kOk && removed) Lists().removed.insert(removed);
    }
    if (status != sr::FileStatus::kNotFound) stores_->ReportError(status, record.id);
    return status;
  }

  const scoped_refptr<sr::RecordStores> stores_;
  const scoped_refptr<storage::SpecialStoragePolicy> policy_;
};

}  // namespace

std::unique_ptr<storage::AlloyBucketRecords> MakeAlloyRecordBuckets(
    scoped_refptr<sr::RecordStores> stores, scoped_refptr<storage::SpecialStoragePolicy> policy) {
  return std::make_unique<RecordBuckets>(std::move(stores), std::move(policy));
}

std::unique_ptr<storage::AlloyBucketRecords> CreateAlloyRecordBuckets(
    StoragePartitionImpl& partition) {
  auto stores = GetAlloyRecordStores(partition);
  return stores ? MakeAlloyRecordBuckets(std::move(stores),
                      partition.browser_context()->GetSpecialStoragePolicy()) : nullptr;
}

void GetAlloyRecordQuotaSettings(storage::OptionalQuotaSettingsCallback callback) {
  storage::GetNominalDynamicSettings(base::FilePath(), /*is_incognito=*/true,
                                     storage::GetDefaultDeviceInfoHelper(), std::move(callback));
}

}  // namespace content
