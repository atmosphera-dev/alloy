// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_SITE_RECORDS_RECORD_STORES_H_
#define BRAVE_ALLOY_SITE_RECORDS_RECORD_STORES_H_

#include <deque>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/functional/callback.h"
#include "base/memory/ref_counted.h"
#include "base/memory/scoped_refptr.h"
#include "base/synchronization/lock.h"
#include "base/task/sequenced_task_runner.h"
#include "base/thread_annotations.h"
#include "base/time/time.h"
#include "brave/alloy/site_records/record_sqlite_vfs.h"
#include "url/gurl.h"
#include "url/origin.h"

namespace alloy::site_records {

class NativeProfileConfiguration;
class RecordStores;

// The right to keep one native store of one record open. The native object that
// owns the database holds this reference, and drops it only after closing the
// database: queued native work can outlive whoever created that object. Lock,
// deletion and the last profile reference wait for it. The last reference may be
// released on any sequence.
class RecordShard final : public base::RefCountedThreadSafe<RecordShard> {
 public:
  RecordShard(const RecordShard&) = delete;
  RecordShard& operator=(const RecordShard&) = delete;

  const std::string& domain() const { return domain_; }
  StorePurpose purpose() const { return purpose_; }
  // Bound to the record generation that was open; a replacement record with the
  // same domain never revives it.
  const RecordCapability& capability() const { return capability_; }
  RecordFileSystem& files() const { return *files_; }
  // Selects this record's encrypted files for a native SQLite database.
  sql::DatabaseOptions Options(sql::DatabaseOptions options = {}) const;
  // Leaves each write-ahead log as it is from now on, for a quick close.
  void StopCheckpoints() const { vfs_->StopCheckpoints(); }
  // Damage closes the record of this site, and I/O faults the profile. Expected
  // refusals after a lock or a deletion are ignored, and so is a full disk.
  void ReportError(FileStatus status) const;
  // Why a call of SQLite failed. It tells a full disk, a lock and a deletion from
  // damage. Every store asks here, with the code of the call that failed.
  FileStatus StatusOf(int sqlite_error) const { return vfs_->StatusOf(sqlite_error); }
  void KeepLogName() { vfs_->KeepLogName(); }

 private:
  friend class base::RefCountedThreadSafe<RecordShard>;
  friend class RecordStores;
  RecordShard(scoped_refptr<RecordStores> owner, uint64_t lease, std::string domain,
              StorePurpose purpose, std::shared_ptr<RecordFileSystem> files,
              RecordCapability capability, std::unique_ptr<RecordSqliteVfs> vfs);
  ~RecordShard();

  const scoped_refptr<RecordStores> owner_;
  const uint64_t lease_;
  const std::string domain_;
  const StorePurpose purpose_;
  const std::shared_ptr<RecordFileSystem> files_;
  const RecordCapability capability_;
  std::unique_ptr<RecordSqliteVfs> vfs_;
};

// Held while another process can still send changes for any site. A lock lets the
// pipe run dry before it closes the stores, so changes that were on their way are
// saved. May be released on any sequence.
class RecordSource final {
 public:
  RecordSource(const RecordSource&) = delete;
  RecordSource& operator=(const RecordSource&) = delete;
  ~RecordSource();

 private:
  friend class RecordStores;
  RecordSource(scoped_refptr<RecordStores> owner, StorePurpose purpose);
  const scoped_refptr<RecordStores> owner_;
  const StorePurpose purpose_;
};

// Every native store kept in the records of one unlocked profile generation.
// It decides nothing about sites: callers pass a principal that the browser has
// already validated. A store that never calls Open stays in memory.
class RecordStores final : public base::RefCountedThreadSafe<RecordStores> {
 public:
  enum class Admission { kExisting, kCreate };
  using Opened = base::OnceCallback<void(FileStatus, scoped_refptr<RecordShard>)>;
  using ErrorCallback = base::RepeatingCallback<void(FileStatus)>;

  // `on_error` may be called on any sequence.
  RecordStores(std::shared_ptr<RecordFileSystem> files, ErrorCallback on_error);
  RecordStores(const RecordStores&) = delete;
  RecordStores& operator=(const RecordStores&) = delete;

  // Call on a sequence that may block; both callbacks run there, never inline.
  // One store of a record is open at a time: a second Open waits for the first
  // lease. `close` asks the native owner to close and release the shard. Refused
  // with kDenied (locked, closing or no record principal), kBusy (the site or all
  // sites are being deleted) or kNotFound (kExisting without a record).
  // While all stores close, only an Open for a live `source` is still admitted.
  void Open(const GURL& url, const url::Origin& origin, StorePurpose purpose,
            Admission admission, base::OnceClosure close, Opened opened,
            const RecordSource* source = nullptr);

  // For changes to stores of this purpose. Null once all stores are closing. The
  // source of cookies ends when every change that came through it is published.
  std::unique_ptr<RecordSource> AddSource(StorePurpose purpose);

  // Blocking. Whether the site has this file, without opening a store or
  // creating a record. kNotFound also means that there is no record.
  FileStatus HasFile(const GURL& url, const url::Origin& origin, StorePurpose purpose,
                     std::string_view name);
  // Blocking. The domains of all records that have this file, and of those that cannot
  // tell because they are damaged.
  FileStatus DomainsWithFile(StorePurpose purpose, std::string_view name,
                             std::vector<std::string>* domains, std::vector<std::string>* damaged);
  // Blocking. Makes every finished write of every store durable in one step. A
  // store that uses it needs no sync of its own: what is published is always the
  // content of all files at one moment. After any other answer than kOk nothing may
  // be called saved: the profile closes, or is locked already.
  FileStatus Publish();

  // After the record's key is gone. Asks this site's stores to close, refuses
  // every Open of this site until they have, and runs `done` with true once none
  // is left. It has no limit of its own, but ends with false when CloseAll gives
  // up: a lock never waits for a deletion that cannot finish.
  void Retire(const GURL& url, const url::Origin& origin, base::OnceCallback<void(bool)> done);

  // Lock and quit: refuses further opens and asks all stores to close, in two steps.
  // Cookies go first, because their last changes exist nowhere else and all stores
  // share the disk. The rest is asked when the cookies are saved, at the latest after
  // half of `limit`.
  // `done` gets true when none is left, or false after `limit`. Then everything
  // else that waits for a store ends with false as well, and so does every later
  // Retire of a site in use. The caller revokes the keys, so a store that is still
  // open can only fail.
  void CloseAll(base::TimeDelta limit, base::OnceCallback<void(bool)> done);
  // The same without a limit for a disk that is slow but works: gives up once
  // nothing has been written for `silence`. A later CloseAll can still set a limit.
  void CloseAllWhileWriting(base::TimeDelta silence, base::OnceCallback<void(bool)> done);

  // Runs `done` when no store is open or being opened and no source is left, or once
  // nothing has been written for `silence`. Without open stores it runs before this
  // returns. Holding the last profile reference in `done` keeps the keys until
  // released stores have saved.
  void WhenUnused(base::TimeDelta silence, base::OnceClosure done);

  // For a store that keeps no database open, such as the bucket lists: it makes
  // each change at once and holds no lease. Refusals come from the record itself.
  RecordFileSystem& files() const { return *files_; }
  // As RecordShard::ReportError, for a fault that was met in |record|. Empty if that is
  // none of a single site.
  void ReportError(FileStatus status, base::UnguessableToken record) const;
  // Whether this answer of a call for one site says that its record is damaged, and not
  // that the profile has been closed.
  bool IsDamageOfSite(FileStatus status) const;

  bool HasOpenStoresForTesting() const;

 private:
  friend class base::RefCountedThreadSafe<RecordStores>;
  friend class RecordShard;
  friend class RecordSource;
  using Key = std::pair<std::string, StorePurpose>;
  struct Request;
  struct Lease;
  struct Waiter;
  ~RecordStores();

  void Start(std::unique_ptr<Request> request);
  FileStatus OpenRecord(const Request& request, std::shared_ptr<RecordFileSystem>* files,
                        RecordCapability* capability, std::unique_ptr<RecordSqliteVfs>* vfs);
  void Released(uint64_t lease);
  void SourceEnded(StorePurpose purpose);
  // The second step of CloseAll.
  void AskTheRest();
  void Expire(uint64_t waiter);
  void GiveUp(uint64_t waiter);
  void GiveUpAll();
  // Whether the other stores wait for the cookies.
  bool BeginClose(base::TimeDelta limit, base::OnceCallback<void(bool)> done);
  // While a store is in use, asks `tell` once nothing has been written for half of
  // `silence`, and with true for all of it. False ends the watch.
  void WatchSilence(base::TimeDelta silence,
                    base::RepeatingCallback<bool(RecordStores&, bool)> tell) {
    WatchSilence(silence, std::move(tell), files_->written_steps(), {});
  }
  void WatchSilence(base::TimeDelta silence,
                    base::RepeatingCallback<bool(RecordStores&, bool)> tell,
                    uint64_t steps, base::TimeDelta quiet);
  // Frees the key, starts the next Open for it and returns finished waiters.
  std::vector<base::OnceClosure> Finish(const Key& key) EXCLUSIVE_LOCKS_REQUIRED(lock_);
  std::vector<base::OnceClosure> FinishWaiters() EXCLUSIVE_LOCKS_REQUIRED(lock_);
  // Removes waiting opens of `domain`, or all without a source, and returns their
  // refusals.
  std::vector<base::OnceClosure> Refuse(const std::string& domain, FileStatus status)
      EXCLUSIVE_LOCKS_REQUIRED(lock_);
  // For an answer of the files themselves. Closes the profile after an I/O fault.
  // Absence, refusals and a full disk are answers, and a damaged site is closed already.
  FileStatus Report(FileStatus status) const;
  bool InUse(const std::string& domain) const EXCLUSIVE_LOCKS_REQUIRED(lock_);
  bool Retiring(const std::string& domain) const EXCLUSIVE_LOCKS_REQUIRED(lock_);
  // The next two return work for the caller to run after it released the lock.
  // `done` is part of it when there is nothing to wait for. `expire` runs at the
  // limit, unless the waiter has finished before.
  using Expiry = void (RecordStores::*)(uint64_t waiter);
  [[nodiscard]] base::OnceClosure AddWaiter(std::string domain, base::TimeDelta limit,
      Expiry expire, base::OnceCallback<void(bool)> done) EXCLUSIVE_LOCKS_REQUIRED(lock_);
  // Whether an open store has to close now.
  bool MustClose(const Key& key) const EXCLUSIVE_LOCKS_REQUIRED(lock_);
  // Takes the close requests of the stores of `domain`, or without one of all stores
  // that have to close now.
  [[nodiscard]] std::vector<base::OnceClosure> TakeCloseRequests(const std::string& domain)
      EXCLUSIVE_LOCKS_REQUIRED(lock_);
  // Refuses waiting opens, asks open stores to close and waits for them, as one
  // step: an open that finishes later finds the waiter and closes by itself.
  [[nodiscard]] std::vector<base::OnceClosure> Leave(std::string domain, FileStatus refusal,
      base::TimeDelta limit, base::OnceCallback<void(bool)> done) EXCLUSIVE_LOCKS_REQUIRED(lock_);

  const std::shared_ptr<RecordFileSystem> files_;
  const ErrorCallback on_error_;
  mutable base::Lock lock_;
  bool closing_ GUARDED_BY(lock_) = false;
  // The limit of CloseAll is over.
  bool gave_up_ GUARDED_BY(lock_) = false;
  uint64_t next_id_ GUARDED_BY(lock_) = 0;
  size_t sources_ GUARDED_BY(lock_) = 0;
  size_t cookie_sources_ GUARDED_BY(lock_) = 0;
  // CloseAll has asked for the cookies only.
  bool cookies_first_ GUARDED_BY(lock_) = false;
  // Keys that are open or being opened.
  std::set<Key> active_ GUARDED_BY(lock_);
  std::map<uint64_t, Lease> leases_ GUARDED_BY(lock_);
  std::map<Key, std::deque<std::unique_ptr<Request>>> waiting_ GUARDED_BY(lock_);
  std::map<uint64_t, Waiter> waiters_ GUARDED_BY(lock_);
};

// Attached by the profile owner before native construction. The getter returns
// null for every context that is not backed by an encrypted profile.
void SetRecordStores(NativeProfileConfiguration& configuration,
                     scoped_refptr<RecordStores> stores);
scoped_refptr<RecordStores> GetRecordStores(const NativeProfileConfiguration& configuration);

}  // namespace alloy::site_records
#endif  // BRAVE_ALLOY_SITE_RECORDS_RECORD_STORES_H_
