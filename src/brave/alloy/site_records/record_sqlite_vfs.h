// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_SITE_RECORDS_RECORD_SQLITE_VFS_H_
#define BRAVE_ALLOY_SITE_RECORDS_RECORD_SQLITE_VFS_H_

#include <memory>
#include <string>

#include "brave/alloy/site_records/record_file_system.h"
#include "sql/database.h"
#include "third_party/sqlite/sqlite3.h"

namespace alloy::site_records {

// Explicit, non-default VFS registration for one trusted record/purpose. All
// paths are virtual namespace names, never OS paths used to select a key.
// Keep this registration alive until its SQLite connections are closed. The
// destructor checks that contract instead of leaving dangling VFS callbacks.
class RecordSqliteVfs {
 public:
  static FileStatus Create(std::shared_ptr<RecordFileSystem> files,
                           RecordCapability capability, StorePurpose purpose,
                           std::unique_ptr<RecordSqliteVfs>* out);
  ~RecordSqliteVfs();
  RecordSqliteVfs(const RecordSqliteVfs&) = delete;
  RecordSqliteVfs& operator=(const RecordSqliteVfs&) = delete;

  const char* name() const;
  // Preserve the caller's rollback/WAL/locking options. Both the option and
  // xFetch/xFileControl enforce no mmap. sql's default VFS wrapper is initialized
  // first and remains unchanged; only this explicitly named VFS is selected.
  sql::DatabaseOptions Options(sql::DatabaseOptions options = {}) const;
  FileStatus last_status() const;
  // Why a call of SQLite failed, by its extended result code. An older failure of
  // the same files has no part in the answer, except for damage, which stays. kOk
  // means that the files did what was asked, so the reason is their content.
  FileStatus StatusOf(int sqlite_error) const;
  // For a store that has to close soon, from any sequence. Refuses all further
  // writes to database files, so that a running checkpoint ends. In WAL mode this
  // loses nothing: every commit is in the log, which can still be written, and the
  // next connection reads it.
  void StopCheckpoints();
  // For databases opened from now on: closing one empties its write-ahead log but
  // keeps the name. A full disk has no room for a new name, so without this a
  // database that was closed cleanly could not even be read. Needs
  // PRAGMA journal_size_limit=0.
  void KeepLogName();
  sqlite3_vfs* vfs_for_testing();

 private:
  struct Impl;
  explicit RecordSqliteVfs(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};
}  // namespace alloy::site_records
#endif  // BRAVE_ALLOY_SITE_RECORDS_RECORD_SQLITE_VFS_H_
