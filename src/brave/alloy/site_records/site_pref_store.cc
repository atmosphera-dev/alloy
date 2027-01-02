// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/site_records/site_pref_store.h"

#include <algorithm>
#include <functional>
#include <utility>

#include "base/functional/bind.h"
#include "base/run_loop.h"
#include "base/strings/string_util.h"
#include "base/task/thread_pool.h"
#include "base/task/bind_post_task.h"
#include "base/threading/thread_restrictions.h"
#include "brave/alloy/site_records/site_pref_store_io.h"
#include "brave/alloy/site_records/site_record_decay.h"
#include "brave/alloy/site_records/native_pref_view.h"
#include "brave/alloy/site_records/pref_cache_clear.h"
#include "url/gurl.h"

namespace alloy::site_records {
namespace {
std::string Domain(const GURL& url) {
  return RecordDomainForPrincipal(url, url::Origin::Create(url));
}
GURL HostUrl(std::string_view host) {
  return RecordPrincipalForHost(host);
}
}  // namespace

std::optional<RecordValueStoreBinding> SitePrefStore::BindManagedOrigin(const url::Origin& origin) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto domain = Domain(origin.GetURL());
  if (!Admitted() || domain.empty() || !SiteKeyActive(domain)) return std::nullopt;
  auto error = base::BindPostTask(base::SequencedTaskRunner::GetCurrentDefault(),
      base::BindRepeating([](base::WeakPtr<SitePrefStore> owner, FileStatus status) {
        if (owner) owner->Fail(status);
      }, weak_factory_.GetWeakPtr()));
  auto binding = BindOriginValueStore(files_, profile_, origin, io_runner_, std::move(error));
  binding.observe_retirement = base::BindRepeating(
      [](base::WeakPtr<SitePrefStore> owner, base::RepeatingCallback<bool()> admitted,
         base::RepeatingClosure retired) -> base::CallbackListSubscription {
        if (!owner) return {};
        return owner->record_retired_.Add(base::BindRepeating(
            [](base::RepeatingCallback<bool()> admitted, base::RepeatingClosure retired) {
              if (!admitted.Run()) retired.Run();
            }, std::move(admitted), std::move(retired)));
      }, weak_factory_.GetWeakPtr(), binding.admitted);
  return binding;
}

class SitePrefStore::NativeCache {
 public:
  ~NativeCache() { ClearPrefCache(values); ClearPrefCache(refused); }
  PrefValueMap values;
  // Native ScopedDictionaryPrefUpdate requires a mutable value even when its
  // write is refused. Never let that borrowed scratch enter the accepted journal.
  PrefValueMap refused;
  base::WeakPtrFactory<NativeCache> weak{this};
};

struct SitePrefStore::State {
  FileStatus status = FileStatus::kOk;
  FileStatus failure = FileStatus::kOk;
  base::DictValue values;
  std::map<std::string, RecordCapability> capabilities;
  base::UnguessableToken ticket;
  RecordDeletion deletion = RecordDeletion::kDeleted;
  GURL retired_site;
  std::vector<RecordInfo> records;
  uint64_t record_size = 0;
  bool all_empty = false;
};

struct SitePrefStore::Request {
  enum Kind { kInitialize, kFlush, kEmbeds, kPreferred, kDelete, kQuery, kVisit, kDecay,
              kList, kSize, kDeleteAll, kEndDeleteAll } kind;
  explicit Request(Kind kind) : kind(kind) {}
  // Answers from what is stored. Changes nothing, also during a deletion of all sites.
  static bool OnlyReads(Kind kind) { return kind == kQuery || kind == kList || kind == kSize; }
  // Whether the end of this site's record outdates the request. App choices are one list
  // that was made from what all sites had, so its owner has to make it again.
  bool DependsOn(std::string_view domain) const {
    return kind == kPreferred || Domain(site) == domain ||
           std::ranges::any_of(embeds, [&](const GURL& embed) { return Domain(embed) == domain; });
  }
  base::UnguessableToken admission;
  base::UnguessableToken since;  // The admission it counts for, if not the current one.
  uint64_t mutation = 0;
  PreferredVersion expected;
  PreferredVersion before;
  GURL site;
  int64_t visit_us = 0;
  base::OnceCallback<void(GURL, Completion)> decay_teardown;
  std::vector<GURL> embeds;
  apps::PreferredApps entries;
  base::OnceCallback<void(Completion)> teardown;
  base::RepeatingCallback<void(const net::AlloyNetworkRecordTarget&, Completion)> all_teardown;
  // After the last record: what Alloy holds of sites that have none.
  bool every_site_began = false;
  bool files_pending = false;
  // The key of the site is gone, so the deletion cannot fail any more.
  bool retired = false;
  // Deleted sites that nobody has admitted again yet.
  std::vector<std::string> gone;
  // How the native owners ended, or for kEndDeleteAll the deletion before it.
  FileStatus retired_status = FileStatus::kOk;
  base::OnceCallback<void(FileStatus, PreferredVersion, RecordDeletion,
                          std::vector<std::string>)> reply;
  base::OnceCallback<void(FileStatus, std::vector<RecordInfo>)> records_reply;
  base::OnceCallback<void(FileStatus, std::string, uint64_t)> size_reply;
};

class SitePrefStore::IO {
 public:
  explicit IO(std::shared_ptr<RecordFileSystem> files)
      : files_(std::move(files)), store_(base::MakeRefCounted<internal::SitePrefStore>(
            files_, base::BindRepeating([](FileStatus) {}))) {}
  /// Execute one admitted journal request; whole-set retirement retains its fence across replies.
  State Execute(Request::Kind kind, base::DictValue values, GURL site,
                std::vector<GURL> embeds, apps::PreferredApps entries, int64_t visit_us) {
    DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
    if (kind == Request::kEndDeleteAll) {
      if (all_fence_.is_empty()) return Capture(FileStatus::kOk);
      const auto status = files_->EndSiteDeletion(all_fence_);
      if (status == FileStatus::kOk) all_fence_ = {};
      return Capture(status);
    }
    if (!store_) return Capture(FileStatus::kCancelled);
    store_->ReadPrefs();
    auto status = store_->last_status();
    base::UnguessableToken ticket;
    if (kind == Request::kDeleteAll) {
      if (status == FileStatus::kOk && all_fence_.is_empty()) {
        store_->ApplySnapshot(std::move(values));
        status = store_->Flush();
        if (status == FileStatus::kOk) status = files_->BeginSiteDeletion(&all_fence_);
      }
      std::vector<RecordInfo> records;
      if (status == FileStatus::kOk) status = files_->ListRecords(&records);
      if (status == FileStatus::kOk && !records.empty()) {
        site = HostUrl(records.front().domain);
        status = store_->RetireRecord(records.front(), &ticket);
        if (status == FileStatus::kOk) retiring_.emplace(ticket, records.front().domain);
      }
      auto state = Capture(status);
      state.ticket = ticket; state.retired_site = std::move(site);
      state.all_empty = status == FileStatus::kOk && records.empty();
      return state;
    }
    if (status == FileStatus::kOk && kind != Request::kInitialize && !Request::OnlyReads(kind)) {
      store_->ApplySnapshot(std::move(values));
      if (kind == Request::kEmbeds) status = store_->SetFirstPartyEmbeds(site, embeds);
      else if (kind == Request::kPreferred) status = store_->SetPreferredApps(entries);
      else if (kind == Request::kVisit) {
        RecordInfo record;
        status = files_->ResolveRecord(site, url::Origin::Create(site), true, &record);
        if (status == FileStatus::kOk) status = files_->RecordVisit(record.id, visit_us);
      }
      else if (kind == Request::kDelete || kind == Request::kDecay) {
        std::optional<RecordInfo> expired;
        if (kind == Request::kDecay) {
          status = NextDecayedRecord(*files_, DecayNowMicros(), &expired);
          if (expired) site = HostUrl(expired->domain);
        }
        if (status == FileStatus::kOk && (kind == Request::kDelete || expired))
          status = expired ? store_->RetireRecord(*expired, &ticket)
                           : store_->RetireSite(site, &ticket);
        if (kind == Request::kDecay && (status == FileStatus::kBusy || status == FileStatus::kNotFound))
          status = FileStatus::kOk;
        if (status == FileStatus::kOk && !ticket.is_empty()) retiring_.emplace(ticket, Domain(site));
      }
      else status = store_->Flush();
    }
    auto state = Capture(status);
    if (status == FileStatus::kOk && kind == Request::kList) {
      state.status = files_->ListRecords(&state.records);
      if (state.status != FileStatus::kOk && state.status != FileStatus::kDenied)
        state.failure = state.status;
    }
    if (status == FileStatus::kOk && kind == Request::kSize) {
      RecordInfo record;
      state.status = files_->ResolveRecord(site, url::Origin::Create(site), false, &record);
      if (state.status == FileStatus::kOk) state.status = files_->RecordSize(record.id, &state.record_size);
      if (state.status == FileStatus::kOk) state.records.push_back(std::move(record));
      // Damage of one site is an answer about that site, and no failure of this store.
      else if (state.status != FileStatus::kNotFound && !IsAdmissionRefusal(state.status) &&
               (state.status != FileStatus::kIntegrity || files_->failure() != FileStatus::kOk))
        state.failure = state.status;
    }
    state.ticket = ticket;
    state.retired_site = std::move(site);
    return state;
  }
  State Finish(base::UnguessableToken ticket) {
    DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
    RecordDeletion deletion = RecordDeletion::kDeletedFilesPending;
    const auto status = files_->FinishRecordDeletion(ticket, &deletion);
    retiring_.erase(ticket);
    auto state = Capture(status);
    state.deletion = deletion;
    return state;
  }
  /// Persist accepted native edits, never replaying snapshots through a delete-all fence.
  State Checkpoint(base::DictValue edits, std::vector<std::string> removed, base::OnceClosure done) {
    DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
    // The journal was flushed before the fence. Native preference mutations are
    // refused while it is held, including shutdown attempts to replay old values.
    if (!all_fence_.is_empty()) {
      if (done) std::move(done).Run();
      return Capture(FileStatus::kOk);
    }
    if (!store_) {
      if (done) std::move(done).Run();
      return Capture(FileStatus::kCancelled);
    }
    store_->ReadPrefs();
    auto status = store_->last_status();
    if (status == FileStatus::kOk) {
      auto next = store_->Snapshot();
      for (auto [key, value] : edits) next.Set(key, std::move(value));
      for (const auto& key : removed) next.Remove(key);
      // Native shutdown fences can run while UI teardown is pending. Preserve
      // every other site's edits, but never reintroduce retired references.
      for (const auto& [ticket, owner] : retiring_) {
        base::DictValue retained;
        status = internal::SitePrefStore::PruneSnapshot(next.Clone(), owner, &retained);
        if (status != FileStatus::kOk) break;
        next = std::move(retained);
      }
      if (status == FileStatus::kOk) {
        store_->ApplySnapshot(std::move(next)); status = store_->Flush();
      }
    }
    if (done) std::move(done).Run();
    auto state = Capture(status);
    if (status == FileStatus::kInvalid && state.failure == FileStatus::kOk) state.failure = status;
    return state;
  }
  void SaveOnDestruction(base::DictValue edits, std::vector<std::string> removed) {
    Checkpoint(std::move(edits), std::move(removed), {});
  }
  void Invalidate() { if (store_) store_->Invalidate(); }
  bool Close() {
    DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
    if (store_) store_->Invalidate();
    store_ = nullptr; retiring_.clear();
    return true;
  }
 private:
  State Capture(FileStatus status) {
    State state;
    state.status = status;
    if (store_) {
      state.failure = store_->last_status();
      state.values = store_->Snapshot();
      state.capabilities = store_->capabilities();
    }
    return state;
  }
  const std::shared_ptr<RecordFileSystem> files_;
  scoped_refptr<internal::SitePrefStore> store_;
  std::map<base::UnguessableToken, std::string> retiring_;
  base::UnguessableToken all_fence_;
  SEQUENCE_CHECKER(sequence_checker_);
};

SitePrefStore::SitePrefStore(std::shared_ptr<RecordFileSystem> files,
    RecordPrefStore::ErrorCallback on_error, scoped_refptr<base::SequencedTaskRunner> io_runner,
    base::RepeatingCallback<bool()> admitted)
    : files_(std::move(files)),
      profile_(files_ ? files_->ProfileCapability(StorePurpose::kProfileSettings) : RecordCapability()),
      on_error_(std::move(on_error)),
      admitted_(std::move(admitted)),
      io_runner_(io_runner ? std::move(io_runner) : base::ThreadPool::CreateSequencedTaskRunner(
          {base::MayBlock(), base::TaskShutdownBehavior::BLOCK_SHUTDOWN})),
      io_(io_runner_, files_), cache_(std::make_unique<NativeCache>()) {
  CHECK(on_error_);
  internal::SitePrefStore::InitializeRegistries();
}

SitePrefStore::~SitePrefStore() {
  if (cache_ && dirty_ && Admitted()) {
    base::DictValue edits; std::vector<std::string> removed;
    for (const auto& key : dirty_keys_) {
      const base::Value* value = nullptr;
      if (cache_->values.GetValue(key, &value)) edits.Set(key, value->Clone());
      else removed.push_back(key);
    }
    io_.AsyncCall(&IO::SaveOnDestruction).WithArgs(std::move(edits), std::move(removed));
  }
}

bool SitePrefStore::Admitted() const {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  return cache_ && !invalidated_ && status_ == FileStatus::kOk && (!admitted_ || admitted_.Run()) &&
      profile_.Allows(StorePurpose::kProfileSettings, StorageAccess::kReadRecordFiles);
}
bool SitePrefStore::SiteKeyActive(std::string_view domain) const {
  const auto own = capabilities_.find(std::string(domain));
  return own == capabilities_.end() || own->second.active();
}
bool SitePrefStore::SiteAdmitted(std::string_view domain) const {
  return Admitted() && SiteKeyActive(domain) && retiring_record_ != domain;
}
bool SitePrefStore::GetValue(std::string_view key, const base::Value** value) const {
  return initialized_ && Admitted() && cache_->values.GetValue(key, value);
}
/// Borrow accepted values only while client mutations are admitted.
bool SitePrefStore::GetMutableValue(std::string_view key, base::Value** value) {
  return !deleting_all_ && initialized_ && Admitted() && cache_->values.GetValue(key, value);
}
base::DictValue SitePrefStore::GetValues() const {
  return initialized_ && Admitted() ? cache_->values.AsDict() : base::DictValue();
}
base::DictValue SitePrefStore::Snapshot() const {
  base::DictValue values;
  if (cache_) for (const auto& [key, value] : cache_->values) values.Set(key, value.Clone());
  return values;
}
void SitePrefStore::AddObserver(PrefStore::Observer* observer) { observers_.AddObserver(observer); }
void SitePrefStore::RemoveObserver(PrefStore::Observer* observer) { observers_.RemoveObserver(observer); }
bool SitePrefStore::HasObservers() const { return !observers_.empty(); }
bool SitePrefStore::IsInitializationComplete() const { return initialized_; }
bool SitePrefStore::ReadOnly() const { return !Admitted(); }
bool SitePrefStore::HasReadErrorDelegate() const { return pending_read_delegates_ != 0; }
FileStatus SitePrefStore::last_status() const {
  return status_ != FileStatus::kOk ? status_ : Admitted() ? FileStatus::kOk : FileStatus::kDenied;
}
PersistentPrefStore::PrefReadError SitePrefStore::GetReadError() const {
  if (!initialized_ && reading_) return PREF_READ_ERROR_ASYNCHRONOUS_TASK_INCOMPLETE;
  const auto status = last_status();
  return status == FileStatus::kOk ? PREF_READ_ERROR_NONE :
      status == FileStatus::kDenied || status == FileStatus::kCancelled ?
      PREF_READ_ERROR_ACCESS_DENIED : PREF_READ_ERROR_FILE_OTHER;
}
/// Latch storage faults and revoke admission, but preserve ordinary client refusals.
FileStatus SitePrefStore::Fail(FileStatus status) {
  if (status_ != FileStatus::kOk) return status_;
  if (IsAdmissionRefusal(status)) return status;
  if (status != FileStatus::kOk) {
    status_ = status;
    dirty_ = false; dirty_keys_.clear();
    io_.AsyncCall(&IO::Invalidate);
    RetireAdmission();
    if (NativeViewsEmpty() && cache_) cache_->values.Clear();
    NotifyChange(kPreferredApps);
    on_error_.Run(status);
  }
  return status;
}
/// A request found the files closed below this store. After damage the owner ends the
/// pages first; ending the native views here would leave live pages without services.
void SitePrefStore::FilesClosed() {
  const auto failure = files_ ? files_->failure() : FileStatus::kOk;
  if (failure == FileStatus::kOk) Invalidate();
  else Fail(failure);
}
void SitePrefStore::Changed(std::string_view key, bool notify, bool persist) {
  scoped_refptr<SitePrefStore> alive(this);
  ++mutation_; AdvanceRevision(key);
  // Hand the completed native mutation to the serialized backing owner before
  // returning or notifying observers. A background profile Lock can then fence
  // this sequence without asking UI to pump a timer or flush callback.
  if (persist) {
    dirty_ = true; dirty_keys_.insert(std::string(key));
    CommitPendingWrite();
  }
  if (notify) NotifyChange(key);
}
/// Publish an admitted client replacement; fenced requests leave accepted state unchanged.
void SitePrefStore::SetValue(std::string_view key, base::Value value, uint32_t) {
  if (!deleting_all_ && initialized_ && Admitted()) NativeSetValue(key, std::move(value), true);
}
/// Replace admitted client state without notifying observers.
void SitePrefStore::SetValueSilently(std::string_view key, base::Value value, uint32_t) {
  if (!deleting_all_ && initialized_ && Admitted()) NativeSetValue(key, std::move(value), false);
}
/// Journal a completed mutable client edit only outside whole-set retirement.
void SitePrefStore::ReportValueChanged(std::string_view key, uint32_t) {
  if (!deleting_all_ && initialized_ && Admitted()) Changed(key, true);
}
void SitePrefStore::RemoveValue(std::string_view key, uint32_t) {
  if (initialized_ && Admitted()) NativeRemoveValue(key);
}
/// Remove matching accepted client preferences without admitting fenced edits.
void SitePrefStore::RemoveValuesByPrefixSilently(std::string_view prefix) {
  if (deleting_all_ || !initialized_ || !Admitted()) return;
  std::vector<std::string> removed;
  for (const auto& [key, value] : cache_->values) if (base::StartsWith(key, prefix)) removed.push_back(key);
  cache_->values.ClearWithPrefix(prefix);
  for (const auto& key : removed) Changed(key, false);
}

bool SitePrefStore::RecordWorkingStateAdmitted(std::string_view domain) const {
  return initialized_ && SiteAdmitted(domain);
}
bool SitePrefStore::WorkingStateAdmitted(const url::Origin& origin) const {
  return RecordWorkingStateAdmitted(RecordDomainForPrincipal(origin.GetURL(), origin)) &&
         !(retiring_every_site_ && net::AlloyNetworkRecordTarget::EverySite().Owns(origin));
}

bool SitePrefStore::CanStartNativeConstruction() const {
  return NativeOwnerOpen() && Admitted();
}
bool SitePrefStore::NativeOwnerOpen() const {
  return initialized_ && !closing_cache_ && (!admitted_ || admitted_.Run());
}
bool SitePrefStore::NativeCacheAlive() const { return cache_ != nullptr; }
bool SitePrefStore::NativeGetValue(std::string_view key, const base::Value** out) const {
  return cache_ && cache_->values.GetValue(key, out);
}
/// Give native mutable transactions disposable scratch while persistence is fenced.
bool SitePrefStore::NativeGetMutableValue(std::string_view key, base::Value** out) {
  if (!cache_) return false;
  if (!deleting_all_) return cache_->values.GetValue(key, out);
  if (!cache_->refused.GetValue(key, out)) {
    const base::Value* value = nullptr;
    if (!cache_->values.GetValue(key, &value)) return false;
    cache_->refused.SetValue(key, value->Clone());
  }
  return cache_->refused.GetValue(key, out);
}
base::DictValue SitePrefStore::NativeGetValues() const {
  return cache_ ? cache_->values.AsDict() : base::DictValue();
}
/// Report writable native-journal admission separately from borrowed-cache lifetime.
bool SitePrefStore::NativeCanPersist() const {
  return !deleting_all_ && initialized_ && !closing_cache_ && Admitted();
}
/// Route native replacements to accepted state or isolated refusal scratch, never both.
void SitePrefStore::NativeSetValue(std::string_view key, base::Value value, bool notify) {
  if (deleting_all_) {
    if (cache_) cache_->refused.SetValue(key, std::move(value));
    return;
  }
  if (cache_ && cache_->values.SetValue(key, std::move(value)))
    Changed(key, notify, NativeCanPersist());
}
/// Publish native changes only when they did not target fenced scratch.
void SitePrefStore::NativeReportValueChanged(std::string_view key, bool notify) {
  if (deleting_all_) return;
  if (cache_) Changed(key, notify, NativeCanPersist());
}
/// Refuse native removals during whole-set retirement without synthetic notifications.
void SitePrefStore::NativeRemoveValue(std::string_view key) {
  if (deleting_all_) return;
  if (cache_ && cache_->values.RemoveValue(key)) Changed(key, true, NativeCanPersist());
}
/// Remove matching native values only outside the write fence.
void SitePrefStore::NativeRemovePrefix(std::string_view prefix) {
  if (deleting_all_) return;
  if (!cache_) return;
  std::vector<std::string> removed;
  for (const auto& [key, value] : cache_->values)
    if (base::StartsWith(key, prefix)) removed.push_back(key);
  cache_->values.ClearWithPrefix(prefix);
  for (const auto& key : removed) Changed(key, false, NativeCanPersist());
}
base::WeakPtr<SitePrefStore::NativeCache> SitePrefStore::GetNativeCacheForTesting() const {
  return cache_ ? cache_->weak.GetWeakPtr() : base::WeakPtr<NativeCache>();
}
void SitePrefStore::CloseNativeCacheAsync(base::OnceClosure done) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (backend_closed_) {
    if (done) base::SequencedTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE, std::move(done));
    return;
  }
  if (done) close_callbacks_.push_back(std::move(done));
  if (!closing_cache_) {
    closing_cache_ = true;
    invalidated_ = true;
    dirty_ = false; dirty_keys_.clear(); RetireAdmission();
    // Do not replace values while a native constructor/teardown has borrowed
    // them. Only the already-started native owner may finish using this cache.
    CloseNativeViews();
  }
  MaybeCloseNativeCache();
}
void SitePrefStore::NativeViewsChanged() {
  MaybeCloseNativeCache();
}
void SitePrefStore::MaybeCloseNativeCache() {
  if (!closing_cache_ || !NativeViewsEmpty() || busy_ || !requests_.empty() ||
      pending_backend_calls_ || pending_read_delegates_) return;
  cache_.reset(); capabilities_.clear();
  if (closing_backend_) return;
  closing_backend_ = true;
  // This also orders destruction of backend snapshots after all admitted work.
  // The reply is a separate UI turn, after any State/Request stack has unwound.
  io_.AsyncCall(&IO::Close).Then(base::BindOnce(
      [](scoped_refptr<SitePrefStore> source, bool) { source->BackendClosed(); },
      base::WrapRefCounted(this)));
}
void SitePrefStore::BackendClosed() {
  backend_closed_ = true;
  auto callbacks = std::move(close_callbacks_);
  for (auto& callback : callbacks) if (callback) std::move(callback).Run();
}

/// Serialize requests and asynchronously refuse new mutations during delete-all.
void SitePrefStore::Enqueue(std::unique_ptr<Request> request) {
  if (deleting_all_ && request->kind != Request::kDeleteAll && request->kind != Request::kEndDeleteAll &&
      !Request::OnlyReads(request->kind) &&
      request->kind != Request::kInitialize && request->kind != Request::kFlush) {
    base::SequencedTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE, base::BindOnce(
        [](std::unique_ptr<Request> request) {
          if (request->reply) std::move(request->reply).Run(FileStatus::kCancelled, {},
              RecordDeletion::kDeleted, {});
        }, std::move(request)));
    return;
  }
  request->admission = request->since.is_empty() ? admission_ : request->since;
  requests_.push_back(std::move(request));
  Pump();
}
void SitePrefStore::Pump() {
  if (busy_ || requests_.empty()) return;
  auto request = std::move(requests_.front()); requests_.pop_front();
  if (!initialized_ && request->kind != Request::kInitialize) {
    requests_.push_front(std::move(request));
    request = std::make_unique<Request>(Request::kInitialize);
    request->admission = admission_;
  }
  busy_ = true;
  if (request->kind == Request::kInitialize && !initialized_) reading_ = true;
  auto status = CompletionStatus(*request, FileStatus::kOk);
  if (request->kind == Request::kPreferred && request->expected != preferred_version())
    status = FileStatus::kBusy;
  // No fault keeps the fence closed once every record is gone.
  if (request->kind == Request::kEndDeleteAll && request->every_site_began) status = FileStatus::kOk;
  if (status != FileStatus::kOk || (request->kind == Request::kInitialize && initialized_)) {
    State state; state.status = status;
    base::SequencedTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE,
        base::BindOnce(&SitePrefStore::Complete, base::WrapRefCounted(this),
                       std::move(request), false, std::move(state)));
    return;
  }
  request->mutation = mutation_;
  request->before = Version(request->kind == Request::kPreferred ? kPreferredApps : kEmbedList);
  const auto kind = request->kind;
  auto site = request->site;
  auto embeds = std::move(request->embeds);
  auto entries = std::move(request->entries);
  ++pending_backend_calls_;
  io_.AsyncCall(&IO::Execute).WithArgs(kind, Snapshot(), std::move(site),
      std::move(embeds), std::move(entries), request->visit_us).Then(base::BindOnce(
          &SitePrefStore::Complete, base::WrapRefCounted(this), std::move(request), true));
}

FileStatus SitePrefStore::CompletionStatus(const Request& request, FileStatus status) const {
  if (status_ != FileStatus::kOk) return status_;
  // A flush saves what is current when its turn comes, so a deletion that ran before
  // it does not outdate it.
  const bool outdated = request.kind != Request::kFlush && request.admission != admission_;
  if ((status == FileStatus::kOk || status == FileStatus::kDenied) &&
      (invalidated_ || !profile_.active() || (admitted_ && !admitted_.Run()) || outdated))
    return FileStatus::kCancelled;
  return status;
}

/// Publish key retirement to native owners before running their asynchronous drain barrier.
void SitePrefStore::Retired(std::unique_ptr<Request> request, State state) {
  capabilities_ = std::move(state.capabilities);
  base::DictValue retained;
  request->retired_status = internal::SitePrefStore::PruneSnapshot(
      Snapshot(), Domain(request->site), &retained);
  if (request->retired_status != FileStatus::kOk) retained = std::move(state.values);
  PrefValueMap next;
  for (auto [key, value] : retained) next.SetValue(key, std::move(value));
  dirty_ = mutation_ != request->mutation;
  if (!dirty_) dirty_keys_.clear();
  in_teardown_ = true;
  retiring_record_ = Domain(request->site);
  RetireSite(retiring_record_);
  request->admission = admission_;
  request->retired = true;
  Install(&next, true, true);
  const auto ticket = state.ticket;
  auto teardown = std::move(request->teardown);
  if (request->all_teardown) {
    teardown = base::BindOnce(request->all_teardown,
        *net::AlloyNetworkRecordTarget::FromPrincipal(request->site, url::Origin::Create(request->site)));
  } else if (request->decay_teardown) {
    teardown = base::BindOnce(std::move(request->decay_teardown), request->site);
  }
  // A synchronous native completion must unwind preparation before any owner
  // can publish notifications. The completion still represents real teardown.
  auto resume = base::BindPostTask(base::SequencedTaskRunner::GetCurrentDefault(),
      base::BindOnce(&SitePrefStore::FinishRetirement,
          base::WrapRefCounted(this), std::move(request), ticket));
  if (teardown) std::move(teardown).Run(std::move(resume));
  else std::move(resume).Run(FileStatus::kOk);
  // Internal native revocation subscribers (e.g. managed downloaders), after
  // native preparation has closed original document/permission admission.
  record_retired_.Notify();
}

/// The last step of deleting all sites: no record is left and none can be made yet.
void SitePrefStore::RetireEverySite(std::unique_ptr<Request> request, State state) {
  request->every_site_began = true;
  in_teardown_ = retiring_every_site_ = true;
  auto teardown = request->all_teardown;
  auto resume = base::BindPostTask(base::SequencedTaskRunner::GetCurrentDefault(), base::BindOnce(
      [](scoped_refptr<SitePrefStore> store, std::unique_ptr<Request> request, State state, FileStatus status) {
        request->retired_status = status;
        store->Complete(std::move(request), false, std::move(state));
      }, base::WrapRefCounted(this), std::move(request), std::move(state)));
  teardown.Run(net::AlloyNetworkRecordTarget::EverySite(), std::move(resume));
}

void SitePrefStore::FinishRetirement(std::unique_ptr<Request> request,
                                    base::UnguessableToken ticket, FileStatus teardown_status) {
  if (teardown_status != FileStatus::kOk) request->retired_status = teardown_status;
  ++pending_backend_calls_;
  io_.AsyncCall(&IO::Finish).WithArgs(ticket).Then(base::BindOnce(
      &SitePrefStore::Finished, base::WrapRefCounted(this), std::move(request)));
}

/// Note down whose next record can be opened. Until now the old one stood in its way.
void SitePrefStore::Finished(std::unique_ptr<Request> request, State state) {
  if (state.status == FileStatus::kOk && request->retired_status == FileStatus::kOk)
    request->gone.push_back(Domain(request->site));
  Complete(std::move(request), true, std::move(state));
}
void SitePrefStore::SetAdmitDeletedSites(Admit admit) { admit_ = std::move(admit); }

/// Complete only the original admission, keeping whole-set retirement serialized and fail-closed.
void SitePrefStore::Complete(std::unique_ptr<Request> request, bool from_backend, State state) {
  scoped_refptr<SitePrefStore> alive(this);
  if (from_backend) { CHECK_GT(pending_backend_calls_, 0u); --pending_backend_calls_; }
  auto status = CompletionStatus(*request, state.status);
  if (!profile_.active()) {
    ClearPrefCache(state.values);
    state.capabilities.clear();
  }
  if ((request->kind == Request::kDelete || request->kind == Request::kDecay ||
       request->kind == Request::kDeleteAll) && !state.ticket.is_empty()) {
    // Key retirement is durable. UI teardown runs between two tasks on the
    // same I/O sequence, while the coordinator keeps admission closed.
    request->site = state.retired_site;
    Retired(std::move(request), std::move(state));
    return;
  }
  if (request->kind == Request::kDeleteAll && status == FileStatus::kOk &&
      request->retired_status == FileStatus::kOk && state.failure == FileStatus::kOk && !state.all_empty) {
    request->files_pending |= state.deletion == RecordDeletion::kDeletedFilesPending;
    PublishRetirementNotifications(true, true);
    request->mutation = mutation_;
    ++pending_backend_calls_;
    io_.AsyncCall(&IO::Execute).WithArgs(Request::kDeleteAll, Snapshot(), GURL(),
        std::vector<GURL>(), apps::PreferredApps(), int64_t{0}).Then(base::BindOnce(
            &SitePrefStore::Complete, base::WrapRefCounted(this), std::move(request), true));
    return;
  }
  if (request->kind == Request::kDeleteAll && status == FileStatus::kOk &&
      request->retired_status == FileStatus::kOk && state.failure == FileStatus::kOk &&
      request->all_teardown && !request->every_site_began) {
    RetireEverySite(std::move(request), std::move(state));
    return;
  }
  if (admit_ && !request->gone.empty()) {
    auto gone = std::exchange(request->gone, {});
    ++pending_backend_calls_;
    admit_.Run(std::move(gone), base::BindOnce(&SitePrefStore::Complete, base::WrapRefCounted(this),
                                               std::move(request), true, std::move(state)));
    return;
  }
  // Native retirement publications may call observers that pump a nested loop.
  // Keep this transaction serialized until every context has published; queued
  // work must not start a second deletion against an unpublished native owner.
  busy_ = request->kind == Request::kDelete || request->kind == Request::kDecay ||
      request->kind == Request::kDeleteAll;
  PreferredVersion published;
  std::vector<std::string> domains;
  // A damaged site has kept what it had, and what the others got is saved.
  const bool partly = status == FileStatus::kIntegrity && state.failure == FileStatus::kOk && Admitted() &&
      (request->kind == Request::kEmbeds || request->kind == Request::kPreferred);
  if (request->kind == Request::kInitialize && !initialized_) {
    initialized_ = true; reading_ = false;
    if (status == FileStatus::kOk) {
      capabilities_ = std::move(state.capabilities);
      if (cache_) for (auto [key, value] : state.values) cache_->values.SetValue(key, std::move(value));
    } else Fail(status);
    observers_.NotifyAllowReentrancy(&PrefStore::Observer::OnInitializationCompleted, status == FileStatus::kOk);
  } else if (status == FileStatus::kOk || partly) {
    if (request->kind == Request::kFlush) {
      capabilities_ = std::move(state.capabilities);
      if (mutation_ == request->mutation) { dirty_ = false; dirty_keys_.clear(); }
    } else if (request->kind == Request::kEmbeds || request->kind == Request::kPreferred) {
      const std::string_view key = request->kind == Request::kPreferred ? kPreferredApps : kEmbedList;
      capabilities_ = std::move(state.capabilities);
      if (Version(key) != request->before) status = partly ? status : FileStatus::kBusy;
      else {
        PrefValueMap next;
        if (cache_) for (const auto& [name, value] : cache_->values) next.SetValue(name, value.Clone());
        if (const auto* value = state.values.Find(key)) next.SetValue(key, value->Clone());
        else next.RemoveValue(key);
        // Also refused without a save, so that says nothing about other changes.
        if (!partly) dirty_ = mutation_ != request->mutation;
        if (!dirty_) dirty_keys_.clear();
        const auto previous_publication = preferred_publication_;
        if (request->kind == Request::kPreferred && !partly) preferred_publication_ = request->expected;
        published = Install(&next, true, false, key);
        preferred_publication_ = previous_publication;
        if (Version(key) != published && !partly) status = FileStatus::kBusy;
      }
    } else if (request->kind == Request::kQuery) {
      status = GetFirstPartyEmbeds(request->site, &domains);
    } else if (request->kind == Request::kDelete || request->kind == Request::kDecay ||
               request->kind == Request::kDeleteAll) {
      status = request->retired_status;
      // A required native barrier is an owner obligation, not a refused client
      // mutation. Preserve cancellation; other refusals cannot leave it usable.
      if (status != FileStatus::kOk && status != FileStatus::kCancelled)
        status = Fail(IsAdmissionRefusal(status) ? FileStatus::kIo : status);
    }
  }
  if (state.failure != FileStatus::kOk && state.failure != FileStatus::kDenied)
    status = Fail(state.failure);
  status = CompletionStatus(*request, status);
  if (status == FileStatus::kCancelled && !profile_.active() && !invalidated_) FilesClosed();
  if (!profile_.active()) {
    request->entries.clear(); request->embeds.clear(); request->site = GURL();
    request->teardown.Reset();
  }
  if (request->kind == Request::kDelete || request->kind == Request::kDecay ||
      request->kind == Request::kDeleteAll)
    PublishRetirementNotifications(status == FileStatus::kOk);
  if (request->every_site_began) retiring_every_site_ = false;
  status = CompletionStatus(*request, status);
  // A lock that overtook the deletion left records behind, so the fence cannot open any
  // more. That is no fault: changes stay refused until the keys are gone.
  const bool overtaken = request->retired_status == FileStatus::kCancelled &&
                         status == FileStatus::kBusy;
  if (request->kind == Request::kEndDeleteAll && !overtaken) {
    deleting_all_ = false;
    if (cache_) ClearPrefCache(cache_->refused);
    if (status != FileStatus::kOk && status != FileStatus::kCancelled)
      Fail(IsAdmissionRefusal(status) ? FileStatus::kIo : status);
  }
  // An error that closed this store meanwhile is no failure of the deletion. The owner has
  // heard of it.
  if (request->retired && request->kind != Request::kDeleteAll && status_ != FileStatus::kOk)
    status = request->retired_status;
  const bool end_all = request->kind == Request::kDeleteAll;
  if (request->files_pending) state.deletion = RecordDeletion::kDeletedFilesPending;
  if (request->records_reply) {
    if (status != FileStatus::kOk) state.records.clear();
    std::move(request->records_reply).Run(status, std::move(state.records));
  }
  if (request->size_reply) {
    const bool found = status == FileStatus::kOk && !state.records.empty();
    std::move(request->size_reply).Run(status, found ? state.records.front().domain : std::string(),
                                       found ? state.record_size : 0);
  }
  if (request->reply) std::move(request->reply).Run(status, published, state.deletion, std::move(domains));
  if (end_all) {
    auto end = std::make_unique<Request>(Request::kEndDeleteAll);
    end->retired_status = status;
    end->every_site_began = request->every_site_began;
    Enqueue(std::move(end));
  }
  if (!requests_.empty()) base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(&SitePrefStore::Pump, base::WrapRefCounted(this)));
  MaybeCloseNativeCache();
}

/// Queue copied catalogue metadata behind prior journal work without creating records.
void SitePrefStore::ListRecordsAsync(
    base::OnceCallback<void(FileStatus, std::vector<RecordInfo>)> completion) {
  auto request = std::make_unique<Request>(Request::kList);
  request->records_reply = std::move(completion);
  Enqueue(std::move(request));
}
void SitePrefStore::GetRecordSizeAsync(GURL site, base::UnguessableToken since,
    base::OnceCallback<void(FileStatus, std::string, uint64_t)> completion) {
  auto request = std::make_unique<Request>(Request::kSize);
  request->site = std::move(site);
  request->since = since;
  request->size_reply = std::move(completion);
  Enqueue(std::move(request));
}
void SitePrefStore::InitializeAsync(Completion completion) {
  auto request = std::make_unique<Request>(Request::kInitialize);
  request->reply = base::BindOnce([](Completion reply, FileStatus status, PreferredVersion,
      RecordDeletion, std::vector<std::string>) { std::move(reply).Run(status); }, std::move(completion));
  Enqueue(std::move(request));
}
void SitePrefStore::FlushAsync(Completion completion) {
  auto request = std::make_unique<Request>(Request::kFlush);
  request->reply = base::BindOnce([](Completion reply, FileStatus status, PreferredVersion,
      RecordDeletion, std::vector<std::string>) { std::move(reply).Run(status); }, std::move(completion));
  Enqueue(std::move(request));
}
/// Bridge blocking callers to the same queue, refusing nested retirement waits.
FileStatus SitePrefStore::Wait(base::OnceCallback<void(Completion)> operation) {
  // Blocking compatibility callers (native tests/pre-init owners) still use
  // exactly the same I/O journal. Browser UI must use the asynchronous methods.
  base::AssertBlockingAllowed();
  if (in_teardown_ || (deleting_all_ && busy_)) return FileStatus::kBusy;
  FileStatus status = FileStatus::kCancelled;
  base::RunLoop loop(base::RunLoop::Type::kNestableTasksAllowed);
  std::move(operation).Run(base::BindOnce([](FileStatus* result, base::OnceClosure quit, FileStatus value) {
    *result = value; std::move(quit).Run();
  }, &status, loop.QuitClosure()));
  loop.Run();
  return status;
}
PersistentPrefStore::PrefReadError SitePrefStore::ReadPrefs() {
  if (!initialized_ && reading_) return PREF_READ_ERROR_ASYNCHRONOUS_TASK_INCOMPLETE;
  if (!initialized_) Wait(base::BindOnce(&SitePrefStore::InitializeAsync, base::WrapRefCounted(this)));
  return GetReadError();
}
void SitePrefStore::ReadPrefsAsync(ReadErrorDelegate* error_delegate) {
  ++pending_read_delegates_;
  InitializeAsync(base::BindOnce([](scoped_refptr<SitePrefStore> store,
      std::unique_ptr<ReadErrorDelegate> delegate, FileStatus) {
    CHECK_GT(store->pending_read_delegates_, 0u); --store->pending_read_delegates_;
    const auto error = store->GetReadError();
    if (delegate && error != PREF_READ_ERROR_NONE) delegate->OnError(error);
  }, base::WrapRefCounted(this), std::unique_ptr<ReadErrorDelegate>(error_delegate)));
}
FileStatus SitePrefStore::Flush() {
  if (!initialized_ || !Admitted()) return last_status() == FileStatus::kOk ? FileStatus::kDenied : last_status();
  return Wait(base::BindOnce(&SitePrefStore::FlushAsync, base::WrapRefCounted(this)));
}
void SitePrefStore::CommitPendingWrite(base::OnceClosure reply, base::OnceClosure done) {
  // PersistentPrefStore's synchronous_done_callback must run where I/O
  // completes, even when the owner cannot pump messages during shutdown.
  // Submit native edits directly to the same serialized backend, merging them
  // with earlier typed publications instead of overwriting their pending value.
  if (closing_backend_) {
    // Native PrefService destruction can still issue an empty flush after its
    // view has closed. Keep the callback threading contract, never reopen data.
    if (!done) done = base::BindOnce([] {});
    if (!reply) reply = base::BindOnce([] {});
    io_runner_->PostTaskAndReply(FROM_HERE, std::move(done), std::move(reply));
    return;
  }
  base::DictValue edits; std::vector<std::string> removed;
  if (NativeCanPersist()) for (const auto& key : dirty_keys_) {
    const base::Value* value = nullptr;
    if (cache_->values.GetValue(key, &value)) edits.Set(key, value->Clone());
    else removed.push_back(key);
  }
  ++pending_backend_calls_;
  io_.AsyncCall(&IO::Checkpoint).WithArgs(std::move(edits), std::move(removed), std::move(done))
      .Then(base::BindOnce(&SitePrefStore::NativeFence, base::WrapRefCounted(this),
          admission_, mutation_, std::move(reply)));
}
void SitePrefStore::NativeFence(base::UnguessableToken admission, uint64_t mutation,
    base::OnceClosure reply, State state) {
  CHECK_GT(pending_backend_calls_, 0u); --pending_backend_calls_;
  if (!profile_.active()) {
    ClearPrefCache(state.values);
    state.capabilities.clear();
  }
  if (state.failure != FileStatus::kOk && state.failure != FileStatus::kDenied) Fail(state.failure);
  if (state.status == FileStatus::kOk && admission == admission_ && Admitted()) {
    capabilities_ = std::move(state.capabilities);
    if (mutation_ == mutation) { dirty_ = false; dirty_keys_.clear(); }
  }
  if (reply) std::move(reply).Run();
  MaybeCloseNativeCache();
}
void SitePrefStore::SchedulePendingLossyWrites() { FlushAsync(base::BindOnce([](FileStatus) {})); }
void SitePrefStore::OnStoreDeletionFromDisk() { Invalidate(); }

SitePrefStore::PreferredVersion SitePrefStore::Install(PrefValueMap* next, bool notify,
    bool admission_changed, std::string_view key) {
  std::vector<std::string> changed;
  if (!cache_) return Version(key);
  cache_->values.GetDifferingKeys(next, &changed);
  for (const auto& name : changed) AdvanceRevision(name);
  if (!changed.empty()) ++mutation_;
  if (admission_changed && std::ranges::find(changed, kPreferredApps) == changed.end())
    changed.emplace_back(kPreferredApps);
  cache_->values.Swap(next);
  const auto installed = Version(key);
  if (notify) for (const auto& name : changed) NotifyChange(name);
  return installed;
}
void SitePrefStore::NotifyChange(std::string_view key) {
  if (in_teardown_) {
    retirement_notifications_.emplace(key);
    // Install native projections now, without delivering ordinary pref or native
    // consumer events. These publications join the same native drain barrier.
    // An ordinary pref observer can delete a record from a nested RunLoop.
    // Preparation must preserve the same checked reentrant traversal contract.
    observers_.NotifyAllowReentrancy([&](auto&& observer) {
      auto publication = std::invoke(&PrefStore::Observer::PreparePrefValueChange, observer, key);
      if (publication) native_retirement_publications_.push_back(std::move(publication));
    });
  } else observers_.NotifyAllowReentrancy(&PrefStore::Observer::OnPrefValueChanged, key);
}
void SitePrefStore::DeferNativeRetirementNotification(base::OnceClosure publication) {
  CHECK(in_teardown_);
  if (publication) native_retirement_publications_.push_back(std::move(publication));
}
/// Release deferred native publications, optionally retaining whole-set queue ownership.
void SitePrefStore::PublishRetirementNotifications(bool success, bool keep_serialized) {
  auto publications = std::move(native_retirement_publications_);
  auto changed = std::move(retirement_notifications_);
  native_retirement_publications_.clear(); retirement_notifications_.clear();
  if (success) {
    for (auto& publication : publications) std::move(publication).Run();
    retiring_record_.clear();
  }
  // Synchronous compatibility calls return kBusy during native publication.
  // Ordinary notifications retain their existing reentrant mutation contract.
  in_teardown_ = false;
  busy_ = keep_serialized;
  if (!success) return;
  for (const auto& key : changed) NotifyChange(key);
}
void SitePrefStore::Invalidate() {
  scoped_refptr<SitePrefStore> alive(this);
  if (invalidated_) return;
  if (!NativeViewsEmpty()) { CloseNativeCacheAsync({}); return; }
  invalidated_ = true; dirty_ = false; dirty_keys_.clear();
  io_.AsyncCall(&IO::Invalidate);
  RetireAdmission(); PrefValueMap empty; Install(&empty, true, true);
}
SitePrefStore::PreferredVersion SitePrefStore::Version(std::string_view key) const {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto found = revisions_.find(key); CHECK(found != revisions_.end());
  return {found->second, admission_};
}
void SitePrefStore::AdvanceRevision(std::string_view key) {
  const auto found = revisions_.find(key);
  if (found != revisions_.end()) found->second = base::UnguessableToken::Create();
}
void SitePrefStore::RetireAdmission() { admission_ = base::UnguessableToken::Create(); }
void SitePrefStore::RetireSite(std::string_view domain) {
  const auto before = admission_;
  RetireAdmission();
  for (auto& waiting : requests_)
    if (waiting->admission == before && !waiting->DependsOn(domain)) waiting->admission = admission_;
}
SitePrefStore::PreferredVersion SitePrefStore::preferred_version() const { return Version(kPreferredApps); }
bool SitePrefStore::PreferredAdmission(const PreferredVersion& version) const {
  return initialized_ && Admitted() && version.admission == admission_;
}
bool SitePrefStore::IsPreferredPublication(const PreferredVersion& expected) const {
  return preferred_publication_ == expected && PreferredAdmission(expected);
}
FileStatus SitePrefStore::GetPreferredApps(apps::PreferredApps* entries) {
  if (!entries) return FileStatus::kInvalid;
  if (!initialized_ || !Admitted()) return last_status() == FileStatus::kOk ? FileStatus::kDenied : last_status();
  const base::Value* value = nullptr;
  if (!cache_->values.GetValue(kPreferredApps, &value)) { entries->clear(); return FileStatus::kOk; }
  if (!value->is_list()) return Fail(FileStatus::kIntegrity);
  const auto status = DecodePreferredAppRecords(value->GetList(), entries);
  return status == FileStatus::kOk ? status : Fail(FileStatus::kIntegrity);
}
void SitePrefStore::PublishPreferredAppsAsync(PreferredVersion expected, apps::PreferredApps entries,
    base::OnceCallback<void(FileStatus, PreferredVersion)> completion) {
  auto request = std::make_unique<Request>(Request::kPreferred);
  request->expected = expected; request->entries = std::move(entries);
  request->reply = base::BindOnce([](base::OnceCallback<void(FileStatus, PreferredVersion)> reply,
      FileStatus status, PreferredVersion version, RecordDeletion, std::vector<std::string>) {
    std::move(reply).Run(status, version);
  }, std::move(completion));
  Enqueue(std::move(request));
}
FileStatus SitePrefStore::PublishPreferredApps(const PreferredVersion& expected,
    const apps::PreferredApps& entries, PreferredVersion* published) {
  if (!published) return FileStatus::kInvalid;
  if (!initialized_ || !Admitted()) return last_status() == FileStatus::kOk ? FileStatus::kDenied : last_status();
  return Wait(base::BindOnce([](scoped_refptr<SitePrefStore> store, PreferredVersion expected,
      apps::PreferredApps entries, PreferredVersion* published, Completion done) {
    store->PublishPreferredAppsAsync(expected, std::move(entries), base::BindOnce(
        [](PreferredVersion* published, Completion done, FileStatus status, PreferredVersion version) {
          if (status == FileStatus::kOk) *published = version;
          std::move(done).Run(status);
        }, published, std::move(done)));
  }, base::WrapRefCounted(this), expected, apps::ClonePreferredApps(entries), published));
}
FileStatus SitePrefStore::SetPreferredApps(const apps::PreferredApps& entries) {
  PreferredVersion published;
  return PublishPreferredApps(preferred_version(), entries, &published);
}

FileStatus SitePrefStore::GetFirstPartyEmbeds(const GURL& outer, std::vector<std::string>* domains) {
  if (!domains) return FileStatus::kInvalid;
  if (!initialized_ || !Admitted()) return last_status() == FileStatus::kOk ? FileStatus::kDenied : last_status();
  const auto owner = Domain(outer); if (owner.empty()) return FileStatus::kInvalid;
  if (!SiteKeyActive(owner)) return FileStatus::kDenied;
  std::vector<std::string> result;
  const base::Value* value = nullptr;
  if (cache_->values.GetValue(kEmbedList, &value)) {
    if (!value->is_dict()) return Fail(FileStatus::kIntegrity);
    if (const auto* entries = value->GetDict().Find(owner)) {
      if (!entries->is_list()) return Fail(FileStatus::kIntegrity);
      for (const auto& entry : entries->GetList()) {
        if (!entry.is_string()) return Fail(FileStatus::kIntegrity);
        auto domain = Domain(HostUrl(entry.GetString()));
        if (domain.empty()) return Fail(FileStatus::kIntegrity);
        if (std::ranges::find(result, domain) == result.end()) result.push_back(std::move(domain));
      }
    }
  }
  *domains = std::move(result); return FileStatus::kOk;
}
bool SitePrefStore::IsConsideredFirstParty(const GURL& outer, const GURL& embedded) const {
  const auto owner = Domain(outer), child = Domain(embedded);
  if (owner.empty() || child.empty() || !SiteAdmitted(owner) || !SiteAdmitted(child)) return false;
  const base::Value* value = nullptr;
  if (!cache_->values.GetValue(kEmbedList, &value) || !value->is_dict()) return false;
  const auto* list = value->GetDict().FindList(owner);
  if (list) for (const auto& entry : *list)
    if (entry.is_string() && Domain(HostUrl(entry.GetString())) == child) return true;
  return false;
}
void SitePrefStore::SetFirstPartyEmbedsAsync(GURL outer, std::vector<GURL> embedded, Completion completion) {
  auto request = std::make_unique<Request>(Request::kEmbeds);
  request->site = std::move(outer); request->embeds = std::move(embedded);
  request->reply = base::BindOnce([](Completion reply, FileStatus status, PreferredVersion,
      RecordDeletion, std::vector<std::string>) { std::move(reply).Run(status); }, std::move(completion));
  Enqueue(std::move(request));
}
void SitePrefStore::GetFirstPartyEmbedsAsync(GURL outer,
    base::OnceCallback<void(FileStatus, std::vector<std::string>)> completion) {
  auto request = std::make_unique<Request>(Request::kQuery); request->site = std::move(outer);
  request->reply = base::BindOnce([](base::OnceCallback<void(FileStatus, std::vector<std::string>)> reply,
      FileStatus status, PreferredVersion, RecordDeletion, std::vector<std::string> entries) {
    if (status != FileStatus::kOk) entries.clear();
    std::move(reply).Run(status, std::move(entries));
  }, std::move(completion));
  Enqueue(std::move(request));
}
FileStatus SitePrefStore::SetFirstPartyEmbeds(const GURL& outer, const std::vector<GURL>& embedded) {
  if (!initialized_ || !Admitted()) return last_status() == FileStatus::kOk ? FileStatus::kDenied : last_status();
  return Wait(base::BindOnce(&SitePrefStore::SetFirstPartyEmbedsAsync,
      base::WrapRefCounted(this), outer, embedded));
}
FileStatus SitePrefStore::SetConsideredFirstParty(const GURL& outer, const GURL& embedded, bool allowed) {
  std::vector<std::string> domains;
  auto status = GetFirstPartyEmbeds(outer, &domains);
  if (status != FileStatus::kOk) return status;
  const auto child = Domain(embedded); if (child.empty()) return FileStatus::kInvalid;
  std::vector<GURL> sites;
  for (const auto& domain : domains) if (domain != child) sites.push_back(HostUrl(domain));
  if (allowed) sites.push_back(embedded);
  return SetFirstPartyEmbeds(outer, sites);
}
void SitePrefStore::RecordVisitAsync(GURL site, int64_t now_us) {
  if (Domain(site).empty()) return;
  auto request = std::make_unique<Request>(Request::kVisit);
  request->site = std::move(site); request->visit_us = now_us;
  Enqueue(std::move(request));
}
void SitePrefStore::DecayNextAsync(base::OnceCallback<void(GURL, Completion)> teardown,
                                  base::OnceCallback<void(FileStatus, bool)> completion) {
  auto request = std::make_unique<Request>(Request::kDecay);
  auto deleted = std::make_shared<bool>(false);
  request->decay_teardown = base::BindOnce(
      [](std::shared_ptr<bool> deleted, base::OnceCallback<void(GURL, Completion)> teardown,
         GURL site, Completion done) {
        *deleted = true; std::move(teardown).Run(std::move(site), std::move(done));
      }, deleted, std::move(teardown));
  request->reply = base::BindOnce(
      [](std::shared_ptr<bool> deleted, base::OnceCallback<void(FileStatus, bool)> reply,
         FileStatus status, PreferredVersion, RecordDeletion, std::vector<std::string>) {
        std::move(reply).Run(status, *deleted);
      }, deleted, std::move(completion));
  Enqueue(std::move(request));
}
void SitePrefStore::DeleteSiteAsync(GURL site, base::OnceClosure teardown,
    base::OnceCallback<void(FileStatus, RecordDeletion)> completion) {
  DeleteSiteWithTeardownAsync(std::move(site), base::BindOnce(
      [](base::OnceClosure teardown, Completion resumed) {
        if (teardown) std::move(teardown).Run();
        std::move(resumed).Run(FileStatus::kOk);
      }, std::move(teardown)), std::move(completion));
}
/// Queue one fenced whole-catalogue retirement; overlapping requests complete busy.
void SitePrefStore::DeleteAllSitesWithTeardownAsync(
    base::RepeatingCallback<void(const net::AlloyNetworkRecordTarget&, Completion)> teardown,
    base::OnceCallback<void(FileStatus, RecordDeletion)> completion) {
  if (deleting_all_) {
    base::SequencedTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE, base::BindOnce(
        std::move(completion), FileStatus::kBusy, RecordDeletion::kDeleted));
    return;
  }
  deleting_all_ = true;
  auto request = std::make_unique<Request>(Request::kDeleteAll);
  request->all_teardown = std::move(teardown);
  request->reply = base::BindOnce([](base::OnceCallback<void(FileStatus, RecordDeletion)> reply,
      FileStatus status, PreferredVersion, RecordDeletion deletion, std::vector<std::string>) {
    std::move(reply).Run(status, deletion);
  }, std::move(completion));
  Enqueue(std::move(request));
}
void SitePrefStore::DeleteSiteWithTeardownAsync(GURL site,
    base::OnceCallback<void(Completion)> teardown,
    base::OnceCallback<void(FileStatus, RecordDeletion)> completion) {
  auto request = std::make_unique<Request>(Request::kDelete);
  request->site = std::move(site); request->teardown = std::move(teardown);
  request->reply = base::BindOnce([](base::OnceCallback<void(FileStatus, RecordDeletion)> reply,
      FileStatus status, PreferredVersion, RecordDeletion deletion, std::vector<std::string>) {
    std::move(reply).Run(status, deletion);
  }, std::move(completion));
  Enqueue(std::move(request));
}
FileStatus SitePrefStore::DeleteSite(const GURL& site, std::function<void()> teardown,
    RecordDeletion* result) {
  if (!result) return FileStatus::kInvalid;
  if (!initialized_ || !Admitted()) return last_status() == FileStatus::kOk ? FileStatus::kDenied : last_status();
  return Wait(base::BindOnce([](scoped_refptr<SitePrefStore> store, GURL site,
      std::function<void()> teardown, RecordDeletion* result, Completion done) {
    store->DeleteSiteAsync(site, base::BindOnce([](std::function<void()> action) {
      if (action) action();
    }, std::move(teardown)), base::BindOnce([](RecordDeletion* result, Completion done,
        FileStatus status, RecordDeletion deletion) {
      if (status == FileStatus::kOk) *result = deletion;
      std::move(done).Run(status);
    }, result, std::move(done)));
  }, base::WrapRefCounted(this), site, std::move(teardown), result));
}
}  // namespace alloy::site_records
