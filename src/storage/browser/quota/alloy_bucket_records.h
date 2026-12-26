// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef STORAGE_BROWSER_QUOTA_ALLOY_BUCKET_RECORDS_H_
#define STORAGE_BROWSER_QUOTA_ALLOY_BUCKET_RECORDS_H_

#include <stdint.h>

#include <string>
#include <vector>

#include "base/functional/function_ref.h"
#include "base/time/time.h"
#include "third_party/blink/public/common/storage_key/storage_key.h"

namespace storage {

// Where an in-memory quota table keeps the buckets that must outlive it. The
// table stays the native one; this holds a copy of some of its rows. Called only
// on the quota database sequence, which may block. Two tables of one profile can
// overlap while the older context closes, so the record decides what exists.
class AlloyBucketRecords {
 public:
  struct Row {
    bool operator==(const Row&) const = default;
    // Random and kept, so it also names the bucket's own files. The ids of the
    // other buckets of the table are sequential and end with it.
    int64_t id = 0;
    blink::StorageKey storage_key;
    std::string name;
    int use_count = 0;
    base::Time last_accessed;
    base::Time last_modified;
    base::Time expiration;
    int64_t quota = 0;
    bool persistent = false;
    int durability = 0;
  };

  virtual ~AlloyBucketRecords() = default;

  // Whether this key's site has a place in a record at all. All other buckets
  // stay in memory.
  virtual bool HasRecord(const blink::StorageKey& key) const = 0;
  // Whether its buckets are kept now. Also false while the user lets the site
  // store data only for the session, which can change at any time.
  virtual bool Keeps(const blink::StorageKey& key) const = 0;
  // Every kept bucket. First removes from the records what must not be kept any
  // more, so that nobody reads it. False when any of them cannot be read: the table must then
  // refuse to open, because an empty one would look like deleted data.
  virtual bool Load(std::vector<Row>* rows) = 0;
  // These return only after the change is durable. Create is the only one that may
  // make a new site record. A bucket of the same key and name that is there already
  // stays, and `row` becomes that one: both tables must name the same files. Update
  // changes the row as the record has it now, and UpdateTimes only the times and use
  // counts, never backwards: the rest of a table can be out of date. Neither brings a
  // deleted bucket back: Update fails, and UpdateTimes skips it. Remove also succeeds
  // when the site is gone.
  virtual bool Create(Row* row) = 0;
  virtual bool Update(const blink::StorageKey& key, int64_t id,
                      base::FunctionRef<void(Row&)> change) = 0;
  virtual bool UpdateTimes(const std::vector<Row>& rows) = 0;
  virtual bool Remove(const blink::StorageKey& key, int64_t id) = 0;
  // Whether any table of this process has removed the bucket since it was listed.
  virtual bool WasRemoved(int64_t id) const = 0;
};

}  // namespace storage
#endif  // STORAGE_BROWSER_QUOTA_ALLOY_BUCKET_RECORDS_H_
