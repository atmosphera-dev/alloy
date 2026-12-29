// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CONTENT_BROWSER_INDEXED_DB_INSTANCE_ALLOY_RECORD_DATABASES_H_
#define CONTENT_BROWSER_INDEXED_DB_INSTANCE_ALLOY_RECORD_DATABASES_H_

#include <stdint.h>

#include <optional>

#include "base/files/file_path.h"
#include "base/functional/callback.h"
#include "base/functional/function_ref.h"
#include "base/memory/ref_counted.h"
#include "base/memory/scoped_refptr.h"
#include "components/services/storage/public/cpp/buckets/bucket_id.h"
#include "content/common/content_export.h"
#include "storage/browser/quota/special_storage_policy.h"
#include "url/origin.h"

namespace alloy::site_records {
enum class FileStatus;
class RecordShard;
class RecordStores;
}  // namespace alloy::site_records
namespace blink {
class StorageKey;
}
namespace sql {
struct DatabaseOptions;
}

namespace content::indexed_db {

// How an IndexedDB context reaches site records. `origin_of` names the record of a
// storage key, or nothing when the key's data must stay in memory.
struct CONTENT_EXPORT AlloyRecordAccess {
  AlloyRecordAccess();
  AlloyRecordAccess(const AlloyRecordAccess&);
  AlloyRecordAccess& operator=(const AlloyRecordAccess&);
  ~AlloyRecordAccess();

  std::optional<url::Origin> OriginOf(const blink::StorageKey& key) const;
  // Whether new databases of this key go into its record. False for a site that
  // may store data only for the session, which the user can change at any time.
  bool Keeps(const blink::StorageKey& key) const;
  // The size of a bucket's files, read without opening any of them.
  uint64_t ReadUsage(const blink::StorageKey& key, storage::BucketId bucket) const;
  // Removes a bucket's files. True when none is left, also because the record is
  // gone or being deleted. Only for a bucket that has no open database.
  bool Delete(const blink::StorageKey& key, storage::BucketId bucket) const;

  scoped_refptr<alloy::site_records::RecordStores> stores;
  base::RepeatingCallback<std::optional<url::Origin>(const blink::StorageKey&)> origin_of;
  // May be null.
  scoped_refptr<storage::SpecialStoragePolicy> policy;
};

// All file work for the databases of one bucket that is kept in a site record.
// Paths are names inside the record and mean nothing to the operating system, so
// none of them may reach a base:: file function. Holds the record's lease: every
// native object that has a database open keeps a reference until it is closed.
class CONTENT_EXPORT AlloyRecordDatabases final
    : public base::RefCountedThreadSafe<AlloyRecordDatabases> {
 public:
  AlloyRecordDatabases(scoped_refptr<alloy::site_records::RecordShard> shard,
                       storage::BucketId bucket);
  AlloyRecordDatabases(const AlloyRecordDatabases&) = delete;
  AlloyRecordDatabases& operator=(const AlloyRecordDatabases&) = delete;

  // The bucket's own directory. Never empty.
  const base::FilePath& directory() const { return directory_; }
  bool CreateDirectory() const;
  // Both answer nothing when the record cannot be read now. That is an error for the
  // page: taken for "no", it would look like deleted data.
  std::optional<bool> HasDatabase() const;
  std::optional<bool> Exists(const base::FilePath& path) const;
  // Runs `visit` for each database file of the bucket, not for its write-ahead log.
  // False when the directory cannot be read.
  bool ForEachDatabase(base::FunctionRef<void(const base::FilePath&)> visit) const;
  // The size of the databases that pass `filter`, with their write-ahead logs.
  uint64_t Size(base::FunctionRef<bool(const base::FilePath&)> filter) const;
  bool DeleteDatabase(const base::FilePath& path) const;
  bool DeleteAll() const;

  sql::DatabaseOptions Options(sql::DatabaseOptions options) const;
  // Call after an error of SQLite, with its extended code. Faults of the record and
  // damaged content close the record, and an I/O fault the profile. Refusals after a
  // lock or a deletion and a full disk do neither.
  void ReportError(int sqlite_error) const;
  // For content that SQLite could read and that makes no sense.
  void ReportDamage() const;

 private:
  friend class base::RefCountedThreadSafe<AlloyRecordDatabases>;
  ~AlloyRecordDatabases();
  bool Done(alloy::site_records::FileStatus status) const;

  const scoped_refptr<alloy::site_records::RecordShard> shard_;
  const base::FilePath directory_;
};

}  // namespace content::indexed_db
#endif  // CONTENT_BROWSER_INDEXED_DB_INSTANCE_ALLOY_RECORD_DATABASES_H_
