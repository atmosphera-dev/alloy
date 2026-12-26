// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef NET_EXTRAS_SQLITE_ALLOY_STORE_FILES_H_
#define NET_EXTRAS_SQLITE_ALLOY_STORE_FILES_H_

#include "base/component_export.h"
#include "base/memory/ref_counted.h"
#include "sql/database.h"

namespace net {

// The files of one encrypted site record, as a native SQLite store sees them.
// The store that gets this object opens its database only with these options. It
// never erases, deletes or recreates a database that it cannot use, and never
// answers a load that failed: it closes the database and calls OnFailure() once.
// The database is closed before the last reference is released.
class COMPONENT_EXPORT(NET_EXTRAS) AlloyStoreFiles
    : public base::RefCountedThreadSafe<AlloyStoreFiles> {
 public:
  virtual sql::DatabaseOptions Options() const = 0;
  // On the background sequence of the store.
  virtual void OnFailure(int sqlite_error) = 0;
  // On the same sequence. A full disk refused a statement. The database can be
  // used again, but changes since the last complete commit may be missing.
  virtual void OnDiskFull() = 0;

 protected:
  friend class base::RefCountedThreadSafe<AlloyStoreFiles>;
  virtual ~AlloyStoreFiles() = default;
};

}  // namespace net
#endif  // NET_EXTRAS_SQLITE_ALLOY_STORE_FILES_H_
