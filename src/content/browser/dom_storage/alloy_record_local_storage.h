// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CONTENT_BROWSER_DOM_STORAGE_ALLOY_RECORD_LOCAL_STORAGE_H_
#define CONTENT_BROWSER_DOM_STORAGE_ALLOY_RECORD_LOCAL_STORAGE_H_

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "base/containers/unique_ptr_adapters.h"
#include "base/functional/callback.h"
#include "base/functional/callback_helpers.h"
#include "base/memory/ref_counted_delete_on_sequence.h"
#include "base/memory/scoped_refptr.h"
#include "base/memory/weak_ptr.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "brave/alloy/site_records/record_stores.h"
#include "components/services/storage/public/mojom/storage_usage_info.mojom.h"
#include "content/common/content_export.h"
#include "content/public/browser/storage_partition.h"
#include "mojo/public/cpp/bindings/pending_receiver.h"
#include "third_party/blink/public/mojom/dom_storage/storage_area.mojom-forward.h"
#include "url/origin.h"

namespace blink {
class StorageKey;
}
namespace storage {
class LocalStorageImpl;
class SpecialStoragePolicy;
}

namespace content {
class BrowsingDataFilterBuilder;
class StoragePartitionImpl;

// localStorage of all first-party origins of one encrypted site record, in one
// native SQLite database that the browser process owns. It lives on its own
// sequence, together with the database. The database opens when a page first uses
// its storage, not when a document is committed, and closes some time after the
// last page that used it is gone.
class CONTENT_EXPORT AlloyRecordLocalStorage
    : public base::RefCountedDeleteOnSequence<AlloyRecordLocalStorage> {
 public:
  // The usage of all keys, or nothing when it cannot be read now.
  using Usage = std::optional<std::vector<storage::mojom::StorageUsageInfoPtr>>;
  using UsageCallback = base::OnceCallback<void(Usage)>;
  // False when the values may still be on the disk, also in a locked record.
  using DeletedCallback = base::OnceCallback<void(bool)>;
  static constexpr char kFileName[] = "LocalStorage";
  static constexpr base::TimeDelta kIdleTime = base::Seconds(10);
  // Databases of all sites that stay open for `kIdleTime` without a page.
  static constexpr size_t kIdleStores = 16;
  // How long pages wait for the next attempt to open a database that is there, but
  // cannot be opened on a full disk.
  static constexpr base::TimeDelta kRetryTime = base::Seconds(5);

  // Any origin of the record. The methods below may be called on any sequence;
  // callbacks run on the sequence of the caller.
  AlloyRecordLocalStorage(scoped_refptr<alloy::site_records::RecordStores> stores,
                          url::Origin origin);
  AlloyRecordLocalStorage(const AlloyRecordLocalStorage&) = delete;
  AlloyRecordLocalStorage& operator=(const AlloyRecordLocalStorage&) = delete;

  void Bind(const blink::StorageKey& key,
            mojo::PendingReceiver<blink::mojom::StorageArea> receiver);
  // The next two never create a database. `done` always runs. A record that is
  // deleted has no usage and counts as deleted. A locked or damaged one gives no usage,
  // and its values are still there.
  void GetUsage(UsageCallback done);
  void Delete(const blink::StorageKey& key, DeletedCallback done);
  // The context or the record is gone. What pages have sent until their pipes
  // closed is still saved, unless the record is deleted.
  void End();

 private:
  friend class base::RefCountedDeleteOnSequence<AlloyRecordLocalStorage>;
  friend class base::DeleteHelper<AlloyRecordLocalStorage>;
  class Area;
  class IdleSlot;
  enum class State { kClosed, kOpening, kOpen, kFailed };
  // Gets null and the reason when there is no store.
  using Action = base::OnceCallback<void(storage::LocalStorageImpl*,
                                         alloy::site_records::FileStatus)>;
  ~AlloyRecordLocalStorage();

  void BindOnSequence(const blink::StorageKey& key,
                      mojo::PendingReceiver<blink::mojom::StorageArea> receiver,
                      std::unique_ptr<alloy::site_records::RecordSource> source);
  void GetUsageOnSequence(UsageCallback done);
  void DeleteOnSequence(const blink::StorageKey& key, DeletedCallback done);
  void EndOnSequence();
  void Remove(Area* area);
  // kOk when there is a database to open.
  alloy::site_records::FileStatus FindDatabase();
  // Runs `action` now or once the database is open. While the profile closes, it
  // opens only for a page that was there before, named by its live `source`. After
  // damage a page waits for its end, because an answer would look like empty storage.
  void UseForPage(Action action, const alloy::site_records::RecordSource* source);
  void Use(Action action, bool of_page, const alloy::site_records::RecordSource* source);
  // Runs `action` on the open database for something that is no page. The database
  // stays open until the returned closure is gone. After damage, or when it is met
  // meanwhile, `failed` runs instead of what `action` was to do.
  using Operation = base::OnceCallback<void(base::ScopedClosureRunner, storage::LocalStorageImpl*,
                                            alloy::site_records::FileStatus)>;
  void Operate(Operation operation, base::OnceClosure failed);
  // The database cannot be read. The site is closed, or the profile.
  void Fail();
  void OnOpened(alloy::site_records::FileStatus status,
                scoped_refptr<alloy::site_records::RecordShard> shard);
  void OnFailed(alloy::site_records::FileStatus status);
  void RetryOpen();
  // True when no page can still send or wait for anything.
  bool Unused() const;
  void MaybeClose();
  void OnUnused();
  void Close();
  // Closes at once: nothing can be saved or answered any more.
  void Abandon();

  const scoped_refptr<alloy::site_records::RecordStores> stores_;
  const url::Origin origin_;
  State state_ = State::kClosed;
  bool ended_ = false;
  // What to run for each unfinished operation when the database fails.
  std::map<uint64_t, base::OnceClosure> operations_;
  uint64_t next_operation_ = 0;
  struct Waiting {
    Action action;
    bool of_page;
  };
  std::vector<Waiting> waiting_;
  // Set while the database is open. The database holds its own reference.
  scoped_refptr<alloy::site_records::RecordShard> shard_;
  std::unique_ptr<storage::LocalStorageImpl> storage_;
  std::set<std::unique_ptr<Area>, base::UniquePtrComparator> areas_;
  std::unique_ptr<IdleSlot> idle_slot_;
  base::OneShotTimer idle_timer_;
  // Runs while the full disk keeps an existing database from being opened.
  base::OneShotTimer retry_timer_;
  // Set by End() until everything is closed.
  scoped_refptr<AlloyRecordLocalStorage> self_;
  base::WeakPtrFactory<AlloyRecordLocalStorage> weak_factory_{this};
};

// UI-only, after the caller has validated the process, frame and key. Returns
// false when the data of this key stays in memory; then `receiver` is untouched.
// Otherwise it is taken, also when the site is being deleted and gets no storage.
CONTENT_EXPORT bool BindAlloyRecordLocalStorage(
    StoragePartitionImpl& partition,
    const blink::StorageKey& key,
    mojo::PendingReceiver<blink::mojom::StorageArea>& receiver);

// UI-only. Deletes one key from its record, if it has one there. `done` gets false
// when the values may still be there, for example on a full disk or after a lock.
CONTENT_EXPORT void DeleteAlloyRecordLocalStorage(StoragePartitionImpl& partition,
                                                  const blink::StorageKey& key,
                                                  base::OnceCallback<void(bool)> done);

// UI-only. The part of StoragePartition::ClearData() that concerns records. It
// opens only records which `filter` can select, or all without a filter. `done`
// gets false when any selected values may still be there.
CONTENT_EXPORT void ClearAlloyRecordLocalStorage(
    StoragePartitionImpl& partition,
    BrowsingDataFilterBuilder* filter,
    StoragePartition::StorageKeyPolicyMatcherFunction matcher,
    scoped_refptr<storage::SpecialStoragePolicy> policy,
    base::Time begin,
    base::Time end,
    base::OnceCallback<void(bool)> done);

}  // namespace content
#endif  // CONTENT_BROWSER_DOM_STORAGE_ALLOY_RECORD_LOCAL_STORAGE_H_
