// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/site_records/record_stores.h"

#include <algorithm>
#include <iterator>
#include <utility>

#include "base/check.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/memory/ptr_util.h"
#include "base/task/bind_post_task.h"
#include "brave/alloy/site_records/native_profile_configuration.h"

namespace alloy::site_records {
namespace {

const char kRecordStores = 0;
class StoresData final : public base::SupportsUserData::Data {
 public:
  explicit StoresData(scoped_refptr<RecordStores> stores) : stores(std::move(stores)) {}
  const scoped_refptr<RecordStores> stores;
};

void RunAll(std::vector<base::OnceClosure> tasks) {
  for (auto& task : tasks) std::move(task).Run();
}

}  // namespace

struct RecordStores::Request {
  GURL url;
  url::Origin origin;
  Key key;
  Admission admission;
  bool from_source;
  // Bound to the caller's sequence.
  base::OnceClosure close;
  Opened opened;
  scoped_refptr<base::SequencedTaskRunner> runner;
};
struct RecordStores::Lease {
  Key key;
  base::OnceClosure close;
};
struct RecordStores::Waiter {
  // Empty means every site. Only a retirement waits for a single one.
  std::string domain;
  base::OnceCallback<void(bool)> done;
};

RecordShard::RecordShard(scoped_refptr<RecordStores> owner, uint64_t lease, std::string domain,
                         StorePurpose purpose, std::shared_ptr<RecordFileSystem> files,
                         RecordCapability capability, std::unique_ptr<RecordSqliteVfs> vfs)
    : owner_(std::move(owner)), lease_(lease), domain_(std::move(domain)), purpose_(purpose),
      files_(std::move(files)), capability_(std::move(capability)), vfs_(std::move(vfs)) {}
RecordShard::~RecordShard() {
  // Checks that the database is closed before anyone is told that it is.
  vfs_.reset();
  owner_->Released(lease_);
}
sql::DatabaseOptions RecordShard::Options(sql::DatabaseOptions options) const {
  return vfs_->Options(std::move(options));
}
void RecordShard::ReportError(FileStatus status) const {
  owner_->ReportError(status, capability_.record());
}

RecordSource::RecordSource(scoped_refptr<RecordStores> owner, StorePurpose purpose)
    : owner_(std::move(owner)), purpose_(purpose) {}
RecordSource::~RecordSource() { owner_->SourceEnded(purpose_); }

RecordStores::RecordStores(std::shared_ptr<RecordFileSystem> files, ErrorCallback on_error)
    : files_(std::move(files)), on_error_(std::move(on_error)) {
  CHECK(files_);
  CHECK(on_error_);
}
RecordStores::~RecordStores() = default;
bool RecordStores::IsDamageOfSite(FileStatus status) const {
  return status == FileStatus::kIntegrity && files_->failure() == FileStatus::kOk;
}
void RecordStores::ReportError(FileStatus status, base::UnguessableToken record) const {
  if (IsDamageOfSite(status) && !record.is_empty()) {
    files_->ReportDamage(record);
    return;
  }
  // A write that a full disk refused changed nothing, and the site hears of it.
  if (status != FileStatus::kOk && status != FileStatus::kNoSpace && !IsAdmissionRefusal(status))
    on_error_.Run(status);
}

void RecordStores::Open(const GURL& url, const url::Origin& origin, StorePurpose purpose,
                        Admission admission, base::OnceClosure close, Opened opened,
                        const RecordSource* source) {
  CHECK(!source || source->owner_ == this);
  auto runner = base::SequencedTaskRunner::GetCurrentDefault();
  auto domain = RecordDomainForPrincipal(url, origin);
  if (domain.empty()) {
    runner->PostTask(FROM_HERE, base::BindOnce(std::move(opened), FileStatus::kDenied, nullptr));
    return;
  }
  auto request = std::make_unique<Request>();
  request->url = url;
  request->origin = origin;
  request->key = {std::move(domain), purpose};
  request->admission = admission;
  request->from_source = !!source;
  request->close = base::BindPostTask(runner, std::move(close));
  request->opened = std::move(opened);
  request->runner = runner;
  auto refusal = FileStatus::kDenied;
  {
    base::AutoLock lock(lock_);
    // A source may open stores until the limit of CloseAll.
    const bool admitted = !closing_ || (source && !gave_up_);
    if (admitted && Retiring(request->key.first)) {
      refusal = FileStatus::kBusy;
    } else if (admitted) {
      const auto key = request->key;
      if (!active_.insert(key).second) {
        waiting_[key].push_back(std::move(request));
        return;
      }
      runner->PostTask(FROM_HERE, base::BindOnce(&RecordStores::Start,
          base::WrapRefCounted(this), std::move(request)));
      return;
    }
  }
  runner->PostTask(FROM_HERE, base::BindOnce(std::move(request->opened), refusal, nullptr));
}

FileStatus RecordStores::OpenRecord(const Request& request,
                                    std::shared_ptr<RecordFileSystem>* files,
                                    RecordCapability* capability,
                                    std::unique_ptr<RecordSqliteVfs>* vfs) {
  RecordInfo record;
  auto status = files_->ResolveRecord(request.url, request.origin,
      request.admission == Admission::kCreate, &record);
  if (status != FileStatus::kOk) return status;
  *capability = files_->Capability(record.id, request.key.second);
  // During delete-all an existing record still resolves, but it must not open.
  status = files_->CheckAccess(*capability, request.key.second, StorageAccess::kWriteRecordFiles);
  if (status != FileStatus::kOk) return status;
  *files = files_;
  return RecordSqliteVfs::Create(files_, *capability, request.key.second, vfs);
}

void RecordStores::Start(std::unique_ptr<Request> request) {
  std::shared_ptr<RecordFileSystem> files;
  RecordCapability capability;
  std::unique_ptr<RecordSqliteVfs> vfs;
  // Closing can begin while the request waits. It must not create a record then.
  const auto refused = [&]() EXCLUSIVE_LOCKS_REQUIRED(lock_) {
    return closing_ && (!request->from_source || gave_up_);
  };
  FileStatus status;
  {
    base::AutoLock lock(lock_);
    status = refused() ? FileStatus::kDenied : FileStatus::kOk;
  }
  if (status == FileStatus::kOk) status = OpenRecord(*request, &files, &capability, &vfs);
  scoped_refptr<RecordShard> shard;
  std::vector<base::OnceClosure> after;
  {
    base::AutoLock lock(lock_);
    if (status == FileStatus::kOk && refused())
      status = FileStatus::kDenied;
    if (status == FileStatus::kOk) {
      const auto id = ++next_id_;
      const auto& [domain, purpose] = request->key;
      // A retirement or close that began meanwhile already waits for this key.
      if (MustClose(request->key)) after.push_back(std::move(request->close));
      leases_.emplace(id, Lease{request->key, std::move(request->close)});
      shard = base::WrapRefCounted(new RecordShard(base::WrapRefCounted(this), id, domain, purpose,
          std::move(files), std::move(capability), std::move(vfs)));
    } else {
      after = Finish(request->key);
    }
  }
  std::move(request->opened).Run(Report(status), std::move(shard));
  RunAll(std::move(after));
}

void RecordStores::Released(uint64_t id) {
  std::vector<base::OnceClosure> after;
  {
    base::AutoLock lock(lock_);
    const auto lease = leases_.find(id);
    CHECK(lease != leases_.end());
    const auto key = lease->second.key;
    leases_.erase(lease);
    after = Finish(key);
  }
  RunAll(std::move(after));
}

std::vector<base::OnceClosure> RecordStores::Finish(const Key& key) {
  std::vector<base::OnceClosure> finished;
  const auto waiting = waiting_.find(key);
  if (waiting != waiting_.end()) {
    // The key stays active for the next caller, on that caller's sequence.
    auto next = std::move(waiting->second.front());
    waiting->second.pop_front();
    if (waiting->second.empty()) waiting_.erase(waiting);
    auto runner = next->runner;
    runner->PostTask(FROM_HERE, base::BindOnce(&RecordStores::Start,
        base::WrapRefCounted(this), std::move(next)));
    return finished;
  }
  active_.erase(key);
  return FinishWaiters();
}

std::vector<base::OnceClosure> RecordStores::FinishWaiters() {
  std::vector<base::OnceClosure> finished;
  for (auto it = waiters_.begin(); it != waiters_.end();) {
    if (InUse(it->second.domain)) {
      ++it;
      continue;
    }
    finished.push_back(base::BindOnce(std::move(it->second.done), true));
    it = waiters_.erase(it);
  }
  return finished;
}

bool RecordStores::InUse(const std::string& domain) const {
  return domain.empty() ? !active_.empty() || sources_ : std::ranges::any_of(active_,
      [&](const Key& key) { return key.first == domain; });
}

bool RecordStores::Retiring(const std::string& domain) const {
  return std::ranges::any_of(waiters_, [&](const auto& entry) {
    return entry.second.domain == domain;
  });
}

bool RecordStores::MustClose(const Key& key) const {
  return Retiring(key.first) ||
         (closing_ && (!cookies_first_ || key.second == StorePurpose::kCookies));
}

std::vector<base::OnceClosure> RecordStores::TakeCloseRequests(const std::string& domain) {
  std::vector<base::OnceClosure> requests;
  for (auto& [id, lease] : leases_)
    if (lease.close && (domain.empty() ? MustClose(lease.key) : lease.key.first == domain))
      requests.push_back(std::move(lease.close));
  return requests;
}

std::vector<base::OnceClosure> RecordStores::Refuse(const std::string& domain, FileStatus status) {
  std::vector<base::OnceClosure> refused;
  std::erase_if(waiting_, [&](auto& entry) {
    if (!domain.empty() && entry.first.first != domain) return false;
    std::erase_if(entry.second, [&](std::unique_ptr<Request>& request) {
      if (domain.empty() && request->from_source) return false;
      refused.push_back(base::BindPostTask(request->runner,
          base::BindOnce(std::move(request->opened), status, nullptr)));
      return true;
    });
    return entry.second.empty();
  });
  return refused;
}

base::OnceClosure RecordStores::AddWaiter(std::string domain, base::TimeDelta limit,
                                          Expiry expire, base::OnceCallback<void(bool)> done) {
  const bool in_use = InUse(domain);
  if (!in_use || gave_up_) return base::BindOnce(std::move(done), !in_use);
  auto runner = base::SequencedTaskRunner::GetCurrentDefault();
  const auto id = ++next_id_;
  waiters_.emplace(id, Waiter{std::move(domain), base::BindPostTask(runner, std::move(done))});
  if (limit.is_max()) return base::DoNothing();
  return base::BindOnce([](scoped_refptr<base::SequencedTaskRunner> runner,
                           base::OnceClosure expire, base::TimeDelta limit) {
    runner->PostDelayedTask(FROM_HERE, std::move(expire), limit);
  }, runner, base::BindOnce(expire, base::WrapRefCounted(this), id), limit);
}

std::vector<base::OnceClosure> RecordStores::Leave(std::string domain, FileStatus refusal,
                                                   base::TimeDelta limit,
                                                   base::OnceCallback<void(bool)> done) {
  auto tasks = Refuse(domain, refusal);
  std::ranges::move(TakeCloseRequests(domain), std::back_inserter(tasks));
  tasks.push_back(AddWaiter(std::move(domain), limit, &RecordStores::GiveUp, std::move(done)));
  return tasks;
}

void RecordStores::Expire(uint64_t id) {
  base::OnceCallback<void(bool)> done;
  {
    base::AutoLock lock(lock_);
    const auto waiter = waiters_.find(id);
    if (waiter == waiters_.end()) return;
    done = std::move(waiter->second.done);
    waiters_.erase(waiter);
  }
  std::move(done).Run(false);
}

void RecordStores::GiveUp(uint64_t id) {
  {
    base::AutoLock lock(lock_);
    if (!waiters_.contains(id)) return;
  }
  GiveUpAll();
}

void RecordStores::GiveUpAll() {
  std::vector<base::OnceClosure> given_up;
  {
    base::AutoLock lock(lock_);
    gave_up_ = true;
    for (auto& [waiter_id, waiter] : std::exchange(waiters_, {}))
      given_up.push_back(base::BindOnce(std::move(waiter.done), false));
  }
  RunAll(std::move(given_up));
}

void RecordStores::Retire(const GURL& url, const url::Origin& origin,
                          base::OnceCallback<void(bool)> done) {
  const auto domain = RecordDomainForPrincipal(url, origin);
  CHECK(!domain.empty());
  std::vector<base::OnceClosure> tasks;
  {
    base::AutoLock lock(lock_);
    tasks = Leave(domain, FileStatus::kBusy, base::TimeDelta::Max(), std::move(done));
  }
  RunAll(std::move(tasks));
}

void RecordStores::CloseAll(base::TimeDelta limit, base::OnceCallback<void(bool)> done) {
  if (BeginClose(limit, std::move(done)) && !limit.is_max())
    base::SequencedTaskRunner::GetCurrentDefault()->PostDelayedTask(FROM_HERE,
        base::BindOnce(&RecordStores::AskTheRest, base::WrapRefCounted(this)), limit / 2);
}

void RecordStores::CloseAllWhileWriting(base::TimeDelta silence,
                                        base::OnceCallback<void(bool)> done) {
  BeginClose(base::TimeDelta::Max(), std::move(done));
  WatchSilence(silence, base::BindRepeating([](RecordStores& self, bool over) {
    {
      base::AutoLock lock(self.lock_);
      if (self.gave_up_ || !self.InUse({})) return false;
    }
    if (over) self.GiveUpAll();
    // The cookies that the rest waits for do not come any more.
    else self.AskTheRest();
    return !over;
  }));
}

void RecordStores::WatchSilence(base::TimeDelta silence,
                                base::RepeatingCallback<bool(RecordStores&, bool)> tell,
                                uint64_t steps, base::TimeDelta quiet) {
  // Often, so that nothing holds the stores for long once they are done.
  const auto pause = std::min(base::Seconds(1), silence / 2);
  base::SequencedTaskRunner::GetCurrentDefault()->PostDelayedTask(FROM_HERE, base::BindOnce(
      [](scoped_refptr<RecordStores> self, base::TimeDelta silence,
         base::RepeatingCallback<bool(RecordStores&, bool)> tell, uint64_t steps,
         base::TimeDelta quiet, base::TimeDelta pause) {
        const auto now = self->files_->written_steps();
        quiet = now == steps ? quiet + pause : base::TimeDelta();
        if (quiet < silence / 2) {
          base::AutoLock lock(self->lock_);
          if (!self->InUse({})) return;
        } else if (!tell.Run(*self, quiet >= silence)) {
          return;
        }
        self->WatchSilence(silence, std::move(tell), now, quiet);
      }, base::WrapRefCounted(this), silence, std::move(tell), steps, quiet, pause), pause);
}

bool RecordStores::BeginClose(base::TimeDelta limit, base::OnceCallback<void(bool)> done) {
  bool cookies_first;
  std::vector<base::OnceClosure> tasks;
  {
    base::AutoLock lock(lock_);
    closing_ = true;
    cookies_first = cookies_first_ = cookie_sources_ != 0;
    tasks = Leave({}, FileStatus::kDenied, limit, std::move(done));
  }
  RunAll(std::move(tasks));
  return cookies_first;
}

void RecordStores::AskTheRest() {
  std::vector<base::OnceClosure> tasks;
  {
    base::AutoLock lock(lock_);
    if (!std::exchange(cookies_first_, false)) return;
    tasks = TakeCloseRequests({});
  }
  RunAll(std::move(tasks));
}

std::unique_ptr<RecordSource> RecordStores::AddSource(StorePurpose purpose) {
  base::AutoLock lock(lock_);
  if (closing_) return nullptr;
  ++sources_;
  if (purpose == StorePurpose::kCookies) ++cookie_sources_;
  return base::WrapUnique(new RecordSource(base::WrapRefCounted(this), purpose));
}

void RecordStores::SourceEnded(StorePurpose purpose) {
  std::vector<base::OnceClosure> after;
  bool cookies_saved = false;
  {
    base::AutoLock lock(lock_);
    CHECK(sources_);
    --sources_;
    if (purpose == StorePurpose::kCookies) cookies_saved = !--cookie_sources_;
    after = FinishWaiters();
  }
  if (cookies_saved) AskTheRest();
  RunAll(std::move(after));
}

FileStatus RecordStores::HasFile(const GURL& url, const url::Origin& origin, StorePurpose purpose,
                                 std::string_view name) {
  RecordInfo record;
  auto status = files_->ResolveRecord(url, origin, false, &record);
  if (status != FileStatus::kOk) return Report(status);
  RecordFileInfo info;
  return Report(files_->Stat(files_->Capability(record.id, purpose), purpose, name, &info));
}

FileStatus RecordStores::DomainsWithFile(StorePurpose purpose, std::string_view name,
                                         std::vector<std::string>* domains,
                                         std::vector<std::string>* damaged) {
  std::vector<RecordInfo> records;
  auto status = files_->ListRecords(&records);
  if (status != FileStatus::kOk) return status;
  for (auto& record : records) {
    RecordFileInfo info;
    status = files_->Stat(files_->Capability(record.id, purpose), purpose, name, &info);
    if (status == FileStatus::kOk) domains->push_back(std::move(record.domain));
    else if (IsDamageOfSite(status)) damaged->push_back(std::move(record.domain));
    // A record that is being deleted has nothing to offer. A lock is an answer
    // about all of them, so it is not taken for absence.
    else if (status != FileStatus::kNotFound && (status != FileStatus::kDenied || !files_->unlocked()) &&
             status != FileStatus::kBusy) return Report(status);
  }
  return FileStatus::kOk;
}

FileStatus RecordStores::Publish() { return Report(files_->Sync()); }

FileStatus RecordStores::Report(FileStatus status) const {
  if (status != FileStatus::kOk && status != FileStatus::kNotFound && !IsDamageOfSite(status) &&
      status != FileStatus::kNoSpace && !IsAdmissionRefusal(status)) on_error_.Run(status);
  return status;
}

void RecordStores::WhenUnused(base::TimeDelta silence, base::OnceClosure done) {
  base::OnceClosure task;
  uint64_t id;
  bool waits;
  {
    base::AutoLock lock(lock_);
    task = AddWaiter({}, base::TimeDelta::Max(), &RecordStores::Expire,
                     base::IgnoreArgs<bool>(std::move(done)));
    id = next_id_;
    waits = waiters_.contains(id);
  }
  std::move(task).Run();
  if (!waits) return;
  WatchSilence(silence, base::BindRepeating([](uint64_t id, RecordStores& self, bool over) {
    if (over) self.Expire(id);
    return !over;
  }, id));
}

bool RecordStores::HasOpenStoresForTesting() const {
  base::AutoLock lock(lock_);
  return !active_.empty();
}

void SetRecordStores(NativeProfileConfiguration& configuration,
                     scoped_refptr<RecordStores> stores) {
  CHECK(stores);
  configuration.SetConsumerData(&kRecordStores, std::make_unique<StoresData>(std::move(stores)));
}
scoped_refptr<RecordStores> GetRecordStores(const NativeProfileConfiguration& configuration) {
  const auto* data = static_cast<const StoresData*>(configuration.GetConsumerData(&kRecordStores));
  return data ? data->stores : nullptr;
}

}  // namespace alloy::site_records
