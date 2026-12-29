// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "content/browser/indexed_db/instance/alloy_record_databases.h"

#include <string>
#include <utility>
#include <vector>

#include "base/strings/string_number_conversions.h"
#include "brave/alloy/site_records/record_file_system.h"
#include "brave/alloy/site_records/record_stores.h"
#include "sql/database.h"
#include "sql/error_delegate_util.h"
#include "third_party/blink/public/common/storage_key/storage_key.h"

namespace content::indexed_db {
namespace {
namespace sr = alloy::site_records;
constexpr auto kPurpose = sr::StorePurpose::kIndexedDb;
constexpr char kWal[] = "-wal";
constexpr char kJournal[] = "-journal";

std::string Directory(storage::BucketId bucket) { return base::NumberToString(bucket.value()); }

sr::FileStatus List(sr::RecordFileSystem& files, const sr::RecordCapability& record,
                    const std::string& directory, std::vector<sr::RecordDirectoryEntry>* out) {
  const auto status = files.List(record, kPurpose, directory, out);
  return status == sr::FileStatus::kNotFound ? sr::FileStatus::kOk : status;
}
}  // namespace

AlloyRecordAccess::AlloyRecordAccess() = default;
AlloyRecordAccess::AlloyRecordAccess(const AlloyRecordAccess&) = default;
AlloyRecordAccess& AlloyRecordAccess::operator=(const AlloyRecordAccess&) = default;
AlloyRecordAccess::~AlloyRecordAccess() = default;

std::optional<url::Origin> AlloyRecordAccess::OriginOf(const blink::StorageKey& key) const {
  return stores ? origin_of.Run(key) : std::nullopt;
}

bool AlloyRecordAccess::Keeps(const blink::StorageKey& key) const {
  const auto origin = OriginOf(key);
  return origin && !(policy && policy->IsStorageSessionOnly(origin->GetURL()));
}

uint64_t AlloyRecordAccess::ReadUsage(const blink::StorageKey& key, storage::BucketId bucket) const {
  const auto origin = OriginOf(key);
  if (!origin) return 0;
  sr::RecordInfo record;
  auto status = stores->files().ResolveRecord(origin->GetURL(), *origin, false, &record);
  if (status == sr::FileStatus::kNotFound) return 0;
  std::vector<sr::RecordDirectoryEntry> entries;
  if (status == sr::FileStatus::kOk) {
    status = List(stores->files(), stores->files().Capability(record.id, kPurpose),
                  Directory(bucket), &entries);
  }
  stores->ReportError(status, record.id);
  uint64_t size = 0;
  for (const auto& entry : entries) size += entry.info.length;
  return size;
}

bool AlloyRecordAccess::Delete(const blink::StorageKey& key, storage::BucketId bucket) const {
  const auto origin = OriginOf(key);
  if (!origin) return false;
  sr::RecordInfo record;
  auto status = stores->files().ResolveRecord(origin->GetURL(), *origin, false, &record);
  if (status == sr::FileStatus::kNotFound || status == sr::FileStatus::kBusy) return true;
  if (status == sr::FileStatus::kOk) {
    status = stores->files().Remove(stores->files().Capability(record.id, kPurpose), kPurpose,
                                    Directory(bucket), true);
  }
  if (status == sr::FileStatus::kNotFound) return true;
  stores->ReportError(status, record.id);
  return status == sr::FileStatus::kOk;
}

AlloyRecordDatabases::AlloyRecordDatabases(scoped_refptr<sr::RecordShard> shard,
                                           storage::BucketId bucket)
    : shard_(std::move(shard)), directory_(base::FilePath::FromASCII(Directory(bucket))) {
  CHECK(shard_);
  CHECK(shard_->purpose() == kPurpose);
  CHECK(!bucket.is_null());
}
AlloyRecordDatabases::~AlloyRecordDatabases() = default;

bool AlloyRecordDatabases::Done(sr::FileStatus status) const {
  shard_->ReportError(status);
  return status == sr::FileStatus::kOk;
}

bool AlloyRecordDatabases::CreateDirectory() const {
  sr::RecordFileInfo info;
  const auto status = shard_->files().Stat(shard_->capability(), kPurpose, directory_.value(), &info);
  return Done(status == sr::FileStatus::kNotFound
      ? shard_->files().CreateDirectory(shard_->capability(), kPurpose, directory_.value()) : status);
}

std::optional<bool> AlloyRecordDatabases::Exists(const base::FilePath& path) const {
  sr::RecordFileInfo info;
  const auto status = shard_->files().Stat(shard_->capability(), kPurpose, path.value(), &info);
  if (status == sr::FileStatus::kNotFound) return false;
  return Done(status) ? std::make_optional(true) : std::nullopt;
}

bool AlloyRecordDatabases::ForEachDatabase(
    base::FunctionRef<void(const base::FilePath&)> visit) const {
  std::vector<sr::RecordDirectoryEntry> entries;
  if (!Done(List(shard_->files(), shard_->capability(), directory_.value(), &entries))) return false;
  for (const auto& entry : entries) {
    if (!entry.info.directory && !entry.name.ends_with(kWal) && !entry.name.ends_with(kJournal))
      visit(directory_.Append(entry.name));
  }
  return true;
}

std::optional<bool> AlloyRecordDatabases::HasDatabase() const {
  bool found = false;
  const bool read = ForEachDatabase([&](const base::FilePath&) { found = true; });
  return read ? std::make_optional(found) : std::nullopt;
}

uint64_t AlloyRecordDatabases::Size(base::FunctionRef<bool(const base::FilePath&)> filter) const {
  std::vector<sr::RecordDirectoryEntry> entries;
  if (!Done(List(shard_->files(), shard_->capability(), directory_.value(), &entries))) return 0;
  uint64_t size = 0;
  for (const auto& entry : entries) {
    std::string_view name = entry.name;
    for (const std::string_view suffix : {kWal, kJournal})
      if (name.ends_with(suffix)) name.remove_suffix(suffix.size());
    if (filter(directory_.Append(name))) size += entry.info.length;
  }
  return size;
}

bool AlloyRecordDatabases::DeleteDatabase(const base::FilePath& path) const {
  // The database goes first. A log without its database is ignored by SQLite, but
  // a database without its log would be an older state of what was deleted. So the
  // logs stay when the database does.
  const auto remove = [&](const char* suffix) {
    const auto status = shard_->files().Remove(shard_->capability(), kPurpose, path.value() + suffix);
    return status == sr::FileStatus::kNotFound || Done(status);
  };
  if (!remove("")) return false;
  const bool wal = remove(kWal), journal = remove(kJournal);
  return wal && journal;
}

bool AlloyRecordDatabases::DeleteAll() const {
  const auto status = shard_->files().Remove(shard_->capability(), kPurpose, directory_.value(), true);
  return status == sr::FileStatus::kNotFound || Done(status);
}

sql::DatabaseOptions AlloyRecordDatabases::Options(sql::DatabaseOptions options) const {
  return shard_->Options(std::move(options));
}

void AlloyRecordDatabases::ReportError(int sqlite_error) const {
  auto status = shard_->StatusOf(sqlite_error);
  // The record was readable, so what it contains is not a usable database.
  if ((status == sr::FileStatus::kOk || status == sr::FileStatus::kNotFound) &&
      sql::IsErrorCatastrophic(sqlite_error)) status = sr::FileStatus::kIntegrity;
  if (status != sr::FileStatus::kNotFound) shard_->ReportError(status);
}

void AlloyRecordDatabases::ReportDamage() const { shard_->ReportError(sr::FileStatus::kIntegrity); }

}  // namespace content::indexed_db
