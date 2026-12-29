// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "content/browser/dom_storage/alloy_record_local_storage.h"

#include <algorithm>
#include <atomic>
#include <functional>
#include <utility>

#include "base/barrier_callback.h"
#include "base/functional/bind.h"
#include "base/task/bind_post_task.h"
#include "base/task/thread_pool.h"
#include "brave/alloy/site_records/embedded_state.h"
#include "components/keyed_service/core/keyed_service.h"
#include "components/services/storage/dom_storage/alloy_record_files.h"
#include "components/services/storage/dom_storage/local_storage_impl.h"
#include "content/browser/alloy_embedded_state.h"
#include "content/browser/alloy_record_stores.h"
#include "content/browser/storage_partition_impl.h"
#include "content/public/browser/browser_context.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/browsing_data_filter_builder.h"
#include "mojo/public/cpp/bindings/callback_helpers.h"
#include "mojo/public/cpp/bindings/receiver.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "storage/browser/quota/special_storage_policy.h"
#include "third_party/blink/public/common/storage_key/storage_key.h"
#include "third_party/blink/public/mojom/dom_storage/storage_area.mojom.h"

namespace content {
namespace {

using alloy::site_records::FileStatus;
using alloy::site_records::RecordShard;
using alloy::site_records::RecordSource;
using alloy::site_records::RecordStores;
using alloy::site_records::StorePurpose;
using Bytes = std::vector<uint8_t>;
using Observer = blink::mojom::StorageAreaObserver;
using Source = blink::mojom::StorageAreaSourcePtr;

scoped_refptr<base::SequencedTaskRunner> BlockingRunner() {
  return base::ThreadPool::CreateSequencedTaskRunner(
      {base::MayBlock(), base::WithBaseSyncPrimitives(), base::TaskPriority::USER_BLOCKING,
       base::TaskShutdownBehavior::BLOCK_SHUTDOWN});
}

// Whether this answer means that the site has no value: there is no database, or the
// whole site is being deleted. A locked record cannot be read, but its values are
// back after the next unlock.
bool HoldsNothing(FileStatus status) {
  return status == FileStatus::kNotFound || status == FileStatus::kBusy;
}

// Collects `count` results; `done` gets true when all were.
base::RepeatingCallback<void(bool)> AllOf(size_t count, base::OnceCallback<void(bool)> done) {
  return base::BarrierCallback<bool>(count, base::BindOnce(
      [](base::OnceCallback<void(bool)> done, std::vector<bool> results) {
        std::move(done).Run(std::ranges::all_of(results, std::identity()));
      }, std::move(done)));
}

// Two ways to one answer. A database can give it and report damage at the same time, and
// then only the first one counts. Both are used on one sequence.
template <typename Answer>
std::pair<base::OnceCallback<void(Answer)>, base::OnceCallback<void(Answer)>> FirstOf(
    base::OnceCallback<void(Answer)> done) {
  auto first = base::BindRepeating([](base::OnceCallback<void(Answer)>* done, Answer answer) {
    if (*done) std::move(*done).Run(std::move(answer));
  }, base::Owned(std::make_unique<base::OnceCallback<void(Answer)>>(std::move(done))));
  return {first, first};
}

// Owns the lease for as long as the native database is open.
class LocalStorageFiles final : public storage::AlloyRecordFiles {
 public:
  using Failed = base::RepeatingCallback<void(FileStatus)>;
  LocalStorageFiles(scoped_refptr<RecordShard> shard, Failed failed)
      : shard_(std::move(shard)), failed_(std::move(failed)) {
    shard_->KeepLogName();
  }
  sql::DatabaseOptions Options(sql::DatabaseOptions options) const override {
    return shard_->Options(std::move(options));
  }
  bool IsNew() const override {
    alloy::site_records::RecordFileInfo info;
    const auto status = shard_->files().Stat(shard_->capability(), shard_->purpose(),
                                             AlloyRecordLocalStorage::kFileName, &info);
    return status == FileStatus::kNotFound || (status == FileStatus::kOk && !info.length);
  }
  void OnFailure(int sqlite_error) override {
    auto status = shard_->StatusOf(sqlite_error);
    // The files were readable, so what they contain is not this database.
    if (status == FileStatus::kOk || status == FileStatus::kNotFound) status = FileStatus::kIntegrity;
    shard_->ReportError(status);
    failed_.Run(status);
  }

 private:
  ~LocalStorageFiles() override = default;
  const scoped_refptr<RecordShard> shard_;
  const Failed failed_;
};

}  // namespace

// Stands between a page and the native area. Every committed document binds a
// pipe and adds an observer to it, whether or not it uses localStorage; only the
// first operation asks for the database.
class AlloyRecordLocalStorage::Area final : public blink::mojom::StorageArea {
 public:
  Area(AlloyRecordLocalStorage& owner, const blink::StorageKey& key,
       mojo::PendingReceiver<blink::mojom::StorageArea> receiver, std::unique_ptr<RecordSource> source)
      : owner_(owner), key_(key), source_(std::move(source)), receiver_(this, std::move(receiver)) {
    // Runs after the last message of the page has been handled.
    receiver_.set_disconnect_handler(
        base::BindOnce(&AlloyRecordLocalStorage::Remove, base::Unretained(&owner), this));
  }
  bool used() const { return backend_.is_bound(); }

  void AddObserver(mojo::PendingRemote<Observer> observer) override {
    if (used()) backend_->AddObserver(std::move(observer));
    else observers_.push_back(std::move(observer));
  }
  void Put(const Bytes& key, const Bytes& value, const std::optional<Bytes>& old_value,
           Source source, PutCallback callback) override {
    Backend().Put(key, value, old_value, std::move(source), std::move(callback));
  }
  void Delete(const Bytes& key, const std::optional<Bytes>& old_value, Source source,
              DeleteCallback callback) override {
    Backend().Delete(key, old_value, std::move(source), std::move(callback));
  }
  void DeleteAll(Source source, mojo::PendingRemote<Observer> observer,
                 DeleteAllCallback callback) override {
    Backend().DeleteAll(std::move(source), std::move(observer), std::move(callback));
  }
  void GetAll(mojo::PendingRemote<Observer> observer, GetAllCallback callback) override {
    Backend().GetAll(std::move(observer), std::move(callback));
  }

 private:
  blink::mojom::StorageArea& Backend() {
    if (!used()) {
      auto receiver = backend_.BindNewPipeAndPassReceiver();
      // Refused: the page loses its pipe as well.
      backend_.set_disconnect_handler(base::BindOnce(&AlloyRecordLocalStorage::Remove,
                                                     base::Unretained(&*owner_), this));
      for (auto& observer : observers_) backend_->AddObserver(std::move(observer));
      observers_.clear();
      owner_->UseForPage(base::BindOnce(
          [](const blink::StorageKey& key, mojo::PendingReceiver<blink::mojom::StorageArea> receiver,
             storage::LocalStorageImpl* storage, FileStatus) {
            if (storage) storage->BindStorageArea(key, std::move(receiver));
          }, key_, std::move(receiver)), source_.get());
    }
    return *backend_.get();
  }

  const raw_ref<AlloyRecordLocalStorage> owner_;
  const blink::StorageKey key_;
  // The page can still send its first change. Null when it came too late for that.
  const std::unique_ptr<RecordSource> source_;
  std::vector<mojo::PendingRemote<Observer>> observers_;
  mojo::Remote<blink::mojom::StorageArea> backend_;
  // Closed first, so that a reply which will not come needs no answer.
  mojo::Receiver<blink::mojom::StorageArea> receiver_;
};

class AlloyRecordLocalStorage::IdleSlot final {
 public:
  static std::unique_ptr<IdleSlot> Acquire() {
    if (count_.fetch_add(1) < kIdleStores) return std::unique_ptr<IdleSlot>(new IdleSlot);
    count_.fetch_sub(1);
    return nullptr;
  }
  ~IdleSlot() { count_.fetch_sub(1); }

 private:
  IdleSlot() = default;
  static inline std::atomic<size_t> count_{0};
};

AlloyRecordLocalStorage::AlloyRecordLocalStorage(scoped_refptr<RecordStores> stores,
                                                 url::Origin origin)
    : base::RefCountedDeleteOnSequence<AlloyRecordLocalStorage>(BlockingRunner()),
      stores_(std::move(stores)), origin_(std::move(origin)) {
  CHECK(stores_);
}
AlloyRecordLocalStorage::~AlloyRecordLocalStorage() = default;

void AlloyRecordLocalStorage::Bind(const blink::StorageKey& key,
                                   mojo::PendingReceiver<blink::mojom::StorageArea> receiver) {
  // Taken here and not later: a lock that begins now has to wait for this pipe.
  owning_task_runner()->PostTask(FROM_HERE, base::BindOnce(
      &AlloyRecordLocalStorage::BindOnSequence, base::WrapRefCounted(this), key, std::move(receiver),
      stores_->AddSource(StorePurpose::kDomStorage)));
}
void AlloyRecordLocalStorage::GetUsage(UsageCallback done) {
  owning_task_runner()->PostTask(FROM_HERE, base::BindOnce(
      &AlloyRecordLocalStorage::GetUsageOnSequence, base::WrapRefCounted(this),
      base::BindPostTaskToCurrentDefault(mojo::WrapCallbackWithDefaultInvokeIfNotRun(
          std::move(done), Usage()))));
}
void AlloyRecordLocalStorage::Delete(const blink::StorageKey& key, DeletedCallback done) {
  owning_task_runner()->PostTask(FROM_HERE, base::BindOnce(
      &AlloyRecordLocalStorage::DeleteOnSequence, base::WrapRefCounted(this), key,
      base::BindPostTaskToCurrentDefault(mojo::WrapCallbackWithDefaultInvokeIfNotRun(
          std::move(done), false))));
}
void AlloyRecordLocalStorage::End() {
  owning_task_runner()->PostTask(FROM_HERE, base::BindOnce(
      &AlloyRecordLocalStorage::EndOnSequence, base::WrapRefCounted(this)));
}

void AlloyRecordLocalStorage::BindOnSequence(
    const blink::StorageKey& key, mojo::PendingReceiver<blink::mojom::StorageArea> receiver,
    std::unique_ptr<RecordSource> source) {
  areas_.insert(std::make_unique<Area>(*this, key, std::move(receiver), std::move(source)));
}

void AlloyRecordLocalStorage::GetUsageOnSequence(UsageCallback done) {
  if (const auto status = FindDatabase(); status != FileStatus::kOk) {
    std::move(done).Run(HoldsNothing(status) ? Usage(std::in_place) : Usage());
    return;
  }
  auto [answer, failed] = FirstOf(std::move(done));
  Operate(base::BindOnce([](UsageCallback done, base::ScopedClosureRunner operation,
                            storage::LocalStorageImpl* storage, FileStatus status) {
    if (!storage) {
      std::move(done).Run(HoldsNothing(status) ? Usage(std::in_place) : Usage());
      return;
    }
    storage->GetUsage(base::BindOnce(
        [](base::ScopedClosureRunner, UsageCallback done,
           std::vector<storage::mojom::StorageUsageInfoPtr> usage) {
          std::move(done).Run(std::move(usage));
        }, std::move(operation), std::move(done)));
  }, std::move(answer)), base::BindOnce(std::move(failed), Usage()));
}

void AlloyRecordLocalStorage::DeleteOnSequence(const blink::StorageKey& key, DeletedCallback done) {
  if (const auto status = FindDatabase(); status != FileStatus::kOk) {
    std::move(done).Run(HoldsNothing(status));
    return;
  }
  auto [answer, failed] = FirstOf(std::move(done));
  Operate(base::BindOnce([](const blink::StorageKey& key, DeletedCallback done,
                            base::ScopedClosureRunner operation, storage::LocalStorageImpl* storage,
                            FileStatus status) {
    if (!storage) {
      std::move(done).Run(HoldsNothing(status));
      return;
    }
    storage->DeleteAlloyRecordStorage(key, base::BindOnce(
        [](base::ScopedClosureRunner, DeletedCallback done, bool deleted) {
          std::move(done).Run(deleted);
        }, std::move(operation), std::move(done)));
  }, key, std::move(answer)), base::BindOnce(std::move(failed), false));
}

void AlloyRecordLocalStorage::EndOnSequence() {
  if (!ended_) {
    ended_ = true;
    self_ = this;
    idle_timer_.Stop();
  }
  if (state_ == State::kFailed || (state_ == State::kOpen && !shard_->capability().active())) {
    Abandon();
    return;
  }
  if (retry_timer_.IsRunning()) {
    // The last chance for what pages have sent.
    retry_timer_.Stop();
    RetryOpen();
  }
  // Most of the work is done before the last page has closed its pipe.
  if (state_ == State::kOpen) storage_->Flush();
  MaybeClose();
}

void AlloyRecordLocalStorage::Remove(Area* area) {
  const auto found = areas_.find(area);
  CHECK(found != areas_.end());
  areas_.erase(found);
  MaybeClose();
}

FileStatus AlloyRecordLocalStorage::FindDatabase() {
  if (state_ != State::kClosed) return FileStatus::kOk;
  return stores_->HasFile(origin_.GetURL(), origin_, StorePurpose::kDomStorage, kFileName);
}

void AlloyRecordLocalStorage::Operate(Operation operation, base::OnceClosure failed) {
  if (state_ == State::kFailed) {
    std::move(failed).Run();
    return;
  }
  const auto id = ++next_operation_;
  operations_.emplace(id, std::move(failed));
  // Posted: the native object may still be on the stack.
  base::ScopedClosureRunner ended(base::BindPostTask(owning_task_runner(), base::BindOnce(
      [](scoped_refptr<AlloyRecordLocalStorage> self, uint64_t id) {
        self->operations_.erase(id);
        self->MaybeClose();
      }, base::WrapRefCounted(this), id)));
  Use(base::BindOnce(std::move(operation), std::move(ended)), /*of_page=*/false, nullptr);
}

void AlloyRecordLocalStorage::UseForPage(Action action, const RecordSource* source) {
  Use(std::move(action), /*of_page=*/true, source);
}

void AlloyRecordLocalStorage::Use(Action action, bool of_page, const RecordSource* source) {
  idle_timer_.Stop();
  idle_slot_.reset();
  if (state_ == State::kOpen) {
    std::move(action).Run(storage_.get(), FileStatus::kOk);
    return;
  }
  // After a failure a page waits for good. An answer would look like empty storage;
  // the failure closes the site or the profile, and with it the page.
  waiting_.push_back({std::move(action), of_page});
  if (state_ != State::kClosed) return;
  state_ = State::kOpening;
  stores_->Open(origin_.GetURL(), origin_, StorePurpose::kDomStorage, RecordStores::Admission::kCreate,
      base::BindOnce(&AlloyRecordLocalStorage::EndOnSequence, weak_factory_.GetWeakPtr()),
      base::BindOnce(&AlloyRecordLocalStorage::OnOpened, base::WrapRefCounted(this)), source);
}

void AlloyRecordLocalStorage::OnOpened(FileStatus status, scoped_refptr<RecordShard> shard) {
  CHECK(state_ == State::kOpening);
  if (status == FileStatus::kOk) {
    state_ = State::kOpen;
    shard_ = shard;
    storage_ = std::make_unique<storage::LocalStorageImpl>(base::MakeRefCounted<LocalStorageFiles>(
        std::move(shard), base::BindPostTaskToCurrentDefault(base::BindRepeating(
            &AlloyRecordLocalStorage::OnFailed, weak_factory_.GetWeakPtr()))));
  } else if (alloy::site_records::IsAdmissionRefusal(status) || status == FileStatus::kNotFound ||
             status == FileStatus::kNoSpace) {
    state_ = State::kClosed;
  } else {
    // The files or RecordStores have reported it.
    Fail();
    return;
  }
  for (auto& waiting : std::exchange(waiting_, {}))
    std::move(waiting.action).Run(storage_.get(), status);
  MaybeClose();
}

void AlloyRecordLocalStorage::OnFailed(FileStatus status) {
  if (state_ != State::kOpen) return;
  if (status == FileStatus::kNoSpace && !ended_) {
    // The values are there, but the disk has no room to open their database. An
    // answer would look like empty storage, so pages wait until there is room.
    retry_timer_.Start(FROM_HERE, kRetryTime,
                       base::BindOnce(&AlloyRecordLocalStorage::RetryOpen, base::Unretained(this)));
    return;
  }
  Fail();
}

void AlloyRecordLocalStorage::Fail() {
  state_ = State::kFailed;
  retry_timer_.Stop();
  // Nobody ends what is no page, so it must not wait. The database keeps an operation
  // that it has begun, and may never finish it.
  std::erase_if(waiting_, [](const Waiting& waiting) { return !waiting.of_page; });
  for (auto& [id, failed] : std::exchange(operations_, {})) std::move(failed).Run();
  if (ended_) Abandon();
}

void AlloyRecordLocalStorage::RetryOpen() { storage_->RetryAlloyRecordOpen(); }

bool AlloyRecordLocalStorage::Unused() const {
  // At the end also a pipe that was never used can hold a change that is not read.
  return operations_.empty() && (ended_ ? areas_.empty() : std::ranges::none_of(areas_,
      [](const auto& area) { return area->used(); }));
}

void AlloyRecordLocalStorage::MaybeClose() {
  if (!Unused()) return;
  if (state_ == State::kClosed && ended_) {
    self_ = nullptr;
    return;
  }
  if (state_ == State::kOpen) {
    storage_->WhenAlloyRecordUnused(
        base::BindOnce(&AlloyRecordLocalStorage::OnUnused, weak_factory_.GetWeakPtr()));
  }
}

void AlloyRecordLocalStorage::OnUnused() {
  // Whatever began to use it meanwhile asks again when it is done.
  if (state_ != State::kOpen || !Unused()) return;
  if (ended_ || !(idle_slot_ = IdleSlot::Acquire())) {
    Close();
    return;
  }
  idle_timer_.Start(FROM_HERE, kIdleTime, base::BindOnce(&AlloyRecordLocalStorage::Close,
                                                         base::Unretained(this)));
}

void AlloyRecordLocalStorage::Close() {
  idle_slot_.reset();
  retry_timer_.Stop();
  // Every commit is durable in the log. A lock has little time, so it leaves the
  // log to the next open; a database that closes for lack of use empties it.
  if (ended_ && shard_) shard_->StopCheckpoints();
  shard_ = nullptr;
  state_ = State::kClosed;
  // Commits what is left, then closes the database on this sequence. An Open that
  // comes before that waits in RecordStores for the lease.
  storage_.reset();
  if (ended_) self_ = nullptr;
}

void AlloyRecordLocalStorage::Abandon() {
  auto keep_alive = base::WrapRefCounted(this);
  areas_.clear();
  // After damage nobody can say what is left. Otherwise the record is locked, or gone.
  const auto status = state_ == State::kFailed ? FileStatus::kIo
      : stores_->files().unlocked() ? FileStatus::kNotFound : FileStatus::kDenied;
  for (auto& waiting : std::exchange(waiting_, {})) std::move(waiting.action).Run(nullptr, status);
  Close();
}

namespace {

// Ends with the captured first-party state of the site: at a deletion, and when
// the context goes away.
class LocalStorageService final : public KeyedService {
 public:
  explicit LocalStorageService(scoped_refptr<AlloyRecordLocalStorage> storage)
      : storage_(std::move(storage)) {}
  ~LocalStorageService() override { Shutdown(); }
  void Shutdown() override {
    if (auto storage = std::move(storage_)) storage->End();
  }
  AlloyRecordLocalStorage* storage() { return storage_.get(); }

 private:
  scoped_refptr<AlloyRecordLocalStorage> storage_;
};
const char kLocalStorageServiceKey = 0;

// Null while the site is being deleted.
AlloyRecordLocalStorage* StorageForRecord(StoragePartitionImpl& partition,
                                          scoped_refptr<RecordStores> stores,
                                          const url::Origin& origin) {
  auto state = GetAlloyFirstPartyState(*partition.browser_context(), origin);
  if (!state) return nullptr;
  auto* service = static_cast<LocalStorageService*>(state->GetOrCreateService(
      &kLocalStorageServiceKey, StorePurpose::kDomStorage, base::BindOnce(
          [](scoped_refptr<RecordStores> stores, const url::Origin& origin,
             alloy::site_records::RecordCapability) -> std::unique_ptr<KeyedService> {
            return std::make_unique<LocalStorageService>(
                base::MakeRefCounted<AlloyRecordLocalStorage>(std::move(stores), origin));
          }, std::move(stores), origin)));
  return service ? service->storage() : nullptr;
}

// Records that nobody can read look empty. A deletion counts only when that has not
// happened by its end, which speaks for all of it.
base::OnceCallback<void(bool)> UnlessLocked(StoragePartitionImpl& partition,
                                            base::OnceCallback<void(bool)> done) {
  return base::BindOnce([](base::WeakPtr<StoragePartitionImpl> partition,
                           base::OnceCallback<void(bool)> done, bool deleted) {
    std::move(done).Run(deleted && !(partition && HasLockedAlloyRecords(*partition)));
  }, partition.GetWeakPtr(), std::move(done));
}

// The sites that a clearing selects.
struct Selection {
  // None when they could not be found out.
  std::optional<std::vector<std::string>> domains;
  // Not when one is left out that is damaged. Its values stay until it is deleted.
  bool complete = true;
};

void ClearDomains(base::WeakPtr<StoragePartitionImpl> partition,
                  StoragePartition::StorageKeyPolicyMatcherFunction matcher,
                  scoped_refptr<storage::SpecialStoragePolicy> policy,
                  base::Time begin, base::Time end, base::OnceCallback<void(bool)> done,
                  Selection selection) {
  auto& domains = selection.domains;
  if (!selection.complete) {
    done = base::BindOnce([](base::OnceCallback<void(bool)> done, bool) {
      std::move(done).Run(false);
    }, std::move(done));
  }
  if (!domains) {
    std::move(done).Run(false);
    return;
  }
  auto stores = partition ? GetAlloyRecordStores(*partition) : nullptr;
  if (!stores) {
    // The profile is locked by now, with these sites in it.
    std::move(done).Run(domains->empty());
    return;
  }
  auto cleared = AllOf(domains->size(), std::move(done));
  for (const auto& domain : *domains) {
    auto* storage = StorageForRecord(*partition, stores,
                                     url::Origin::Create(GURL("https://" + domain)));
    if (!storage) {
      // The whole site is being deleted.
      cleared.Run(true);
      continue;
    }
    storage->GetUsage(base::BindOnce(
        [](scoped_refptr<AlloyRecordLocalStorage> storage,
           StoragePartition::StorageKeyPolicyMatcherFunction matcher,
           scoped_refptr<storage::SpecialStoragePolicy> policy, base::Time begin, base::Time end,
           base::OnceCallback<void(bool)> done, AlloyRecordLocalStorage::Usage usage) {
          if (!usage) {
            std::move(done).Run(false);
            return;
          }
          std::erase_if(*usage, [&](const auto& info) {
            return info->last_modified < begin || info->last_modified > end ||
                   (matcher && !matcher.Run(info->storage_key, policy.get()));
          });
          auto deleted = AllOf(usage->size(), std::move(done));
          for (const auto& info : *usage) storage->Delete(info->storage_key, deleted);
        }, base::WrapRefCounted(storage), matcher, policy, begin, end,
        base::OnceCallback<void(bool)>(cleared)));
  }
}

}  // namespace

bool BindAlloyRecordLocalStorage(StoragePartitionImpl& partition, const blink::StorageKey& key,
                                 mojo::PendingReceiver<blink::mojom::StorageArea>& receiver) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  auto stores = GetAlloyRecordStores(partition);
  const auto origin = AlloyRecordOriginForStorageKey(key);
  if (!stores || !origin) return false;
  // Data that must not outlive the session stays in memory. What the record holds
  // from before that was decided goes now; no page gets to read it.
  auto* policy = partition.browser_context()->GetSpecialStoragePolicy();
  if (policy && policy->IsStorageSessionOnly(origin->GetURL())) {
    DeleteAlloyRecordLocalStorage(partition, key, base::DoNothing());
    return false;
  }
  auto taken = std::move(receiver);
  if (auto* storage = StorageForRecord(partition, std::move(stores), *origin))
    storage->Bind(key, std::move(taken));
  return true;
}

void DeleteAlloyRecordLocalStorage(StoragePartitionImpl& partition, const blink::StorageKey& key,
                                   base::OnceCallback<void(bool)> done) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  const auto origin = AlloyRecordOriginForStorageKey(key);
  if (!origin) { std::move(done).Run(true); return; }
  done = UnlessLocked(partition, std::move(done));
  auto stores = GetAlloyRecordStores(partition);
  auto* storage = stores ? StorageForRecord(partition, std::move(stores), *origin) : nullptr;
  if (storage) storage->Delete(key, std::move(done));
  else std::move(done).Run(true);
}

void ClearAlloyRecordLocalStorage(StoragePartitionImpl& partition, BrowsingDataFilterBuilder* filter,
                                  StoragePartition::StorageKeyPolicyMatcherFunction matcher,
                                  scoped_refptr<storage::SpecialStoragePolicy> policy,
                                  base::Time begin, base::Time end,
                                  base::OnceCallback<void(bool)> done) {
  DCHECK_CURRENTLY_ON(BrowserThread::UI);
  done = UnlessLocked(partition, std::move(done));
  auto stores = GetAlloyRecordStores(partition);
  if (!stores) {
    std::move(done).Run(true);
    return;
  }
  auto clear = base::BindOnce(&ClearDomains, partition.GetWeakPtr(), std::move(matcher),
                              std::move(policy), begin, end, std::move(done));
  if (filter && filter->GetMode() == BrowsingDataFilterBuilder::Mode::kDelete) {
    std::set<std::string> domains = filter->GetRegisterableDomains();
    for (const auto& origin : filter->GetOrigins()) {
      auto domain = alloy::site_records::RecordDomainForPrincipal(origin.GetURL(), origin);
      if (!domain.empty()) domains.insert(std::move(domain));
    }
    std::move(clear).Run(Selection{std::vector<std::string>(domains.begin(), domains.end())});
    return;
  }
  BlockingRunner()->PostTaskAndReplyWithResult(FROM_HERE, base::BindOnce(
      [](scoped_refptr<RecordStores> stores) {
        std::vector<std::string> domains, damaged;
        const auto status = stores->DomainsWithFile(StorePurpose::kDomStorage,
                                                    AlloyRecordLocalStorage::kFileName, &domains, &damaged);
        if (status != FileStatus::kOk && !HoldsNothing(status)) return Selection();
        return Selection{std::move(domains), damaged.empty()};
      }, std::move(stores)), std::move(clear));
}

}  // namespace content
