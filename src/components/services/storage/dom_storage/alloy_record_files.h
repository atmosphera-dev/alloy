// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef COMPONENTS_SERVICES_STORAGE_DOM_STORAGE_ALLOY_RECORD_FILES_H_
#define COMPONENTS_SERVICES_STORAGE_DOM_STORAGE_ALLOY_RECORD_FILES_H_

#include "base/memory/ref_counted.h"
#include "sql/database.h"

namespace storage {

// The files of one encrypted site record, as its native localStorage sees them.
// A LocalStorageImpl that gets this object opens its database only with these
// options. It never erases, deletes or recreates a database that it cannot use,
// and never answers a page from memory instead. The object that owns the
// database releases its reference after closing it.
class AlloyRecordFiles : public base::RefCountedThreadSafe<AlloyRecordFiles> {
 public:
  virtual sql::DatabaseOptions Options(sql::DatabaseOptions options) const = 0;
  // Whether there is no database yet, or an empty one.
  virtual bool IsNew() const = 0;
  // The database cannot be opened, read or written. `sqlite_error` is the extended
  // code of the call that failed. A full disk is only reported when an existing
  // database could not even be opened or read. On the sequence of the database,
  // possibly inside a call of SQLite.
  virtual void OnFailure(int sqlite_error) = 0;

 protected:
  friend class base::RefCountedThreadSafe<AlloyRecordFiles>;
  virtual ~AlloyRecordFiles() = default;
};

}  // namespace storage
#endif  // COMPONENTS_SERVICES_STORAGE_DOM_STORAGE_ALLOY_RECORD_FILES_H_
