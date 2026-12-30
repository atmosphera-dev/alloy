// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/site_records/record_cookie_store.h"

#include <algorithm>
#include <deque>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "base/barrier_closure.h"
#include "base/files/file_path.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/memory/weak_ptr.h"
#include "base/task/bind_post_task.h"
#include "base/task/thread_pool.h"
#include "base/timer/timer.h"
#include "brave/alloy/site_records/native_profile_configuration.h"
#include "mojo/public/cpp/bindings/receiver.h"
#include "net/cookies/alloy_cookie_changes.h"
#include "net/cookies/canonical_cookie.h"
#include "net/extras/sqlite/alloy_store_files.h"
#include "net/extras/sqlite/sqlite_persistent_cookie_store.h"
#include "net/log/net_log_with_source.h"
#include "services/network/public/mojom/alloy_cookie_store.mojom.h"
#include "third_party/sqlite/sqlite3.h"
#include "url/gurl.h"
#include "url/origin.h"

namespace alloy::site_records {
namespace {

using Cookies = std::vector<net::CanonicalCookie>;
constexpr char kCookieFile[] = "Cookies";

const char kRecordCookies = 0;
class CookiesData final : public base::SupportsUserData::Data {
 public:
  explicit CookiesData(scoped_refptr<RecordCookieStore> cookies) : cookies(std::move(cookies)) {}
  const scoped_refptr<RecordCookieStore> cookies;
};

std::string DomainForHost(std::string_view host) {
  const GURL url = RecordPrincipalForHost(host);
  return url.is_valid() ? RecordDomainForPrincipal(url, url::Origin::Create(url)) : std::string();
}

scoped_refptr<base::SequencedTaskRunner> MakeRunner() {
  return base::ThreadPool::CreateSequencedTaskRunner(
      {base::MayBlock(), base::TaskPriority::USER_BLOCKING,
       base::TaskShutdownBehavior::BLOCK_SHUTDOWN});
}

// What one native cookie database knows of its record. It owns the lease.
class CookieFiles final : public net::AlloyStoreFiles {
 public:
  using Failed = base::OnceCallback<void(FileStatus)>;
  CookieFiles(scoped_refptr<RecordShard> shard, Failed failed, base::RepeatingClosure disk_full)
      : shard_(std::move(shard)), failed_(std::move(failed)), disk_full_(std::move(disk_full)) {}

  // Nothing here waits for the disk. RecordStores::Publish() makes the content of
  // all files at one moment durable, which SQLite recovers from as it does after
  // the end of a process. The lease makes this the only connection. Exclusive
  // locking also keeps the journal open, and closing a changed file publishes.
  sql::DatabaseOptions Options() const override {
    return shard_->Options(sql::DatabaseOptions().set_exclusive_locking(true).set_no_sync(true));
  }
  void OnFailure(int sqlite_error) override {
    auto status = shard_->StatusOf(sqlite_error);
    // The files were readable, so what they contain is not a cookie database.
    if (status == FileStatus::kOk || status == FileStatus::kNotFound) status = FileStatus::kIntegrity;
    shard_->ReportError(status);
    std::move(failed_).Run(status);
  }
  void OnDiskFull() override { disk_full_.Run(); }

 private:
  ~CookieFiles() override = default;
  const scoped_refptr<RecordShard> shard_;
  Failed failed_;
  const base::RepeatingClosure disk_full_;
};

}  // namespace

// The site a cookie belongs to, or empty for embedded state.
static std::string SiteOfCookie(const net::CanonicalCookie& cookie) {
  const auto domain = DomainForHost(cookie.DomainWithoutDot());
  if (const auto& partition = cookie.PartitionKey(); partition && !domain.empty()) {
    const GURL site = partition->site().GetURL();
    if (partition->nonce() || partition->IsThirdParty() ||
        RecordDomainForPrincipal(site, url::Origin::Create(site)) != domain) return {};
  }
  return domain;
}

std::string RecordDomainForCookie(const net::CanonicalCookie& cookie) {
  return cookie.IsPersistent() ? SiteOfCookie(cookie) : std::string();
}

CookieCounts CountCookies(const std::vector<net::CanonicalCookie>& cookies, std::string_view domain) {
  CookieCounts counts;
  for (const auto& cookie : cookies)
    if (!domain.empty() && SiteOfCookie(cookie) == domain)
      ++(cookie.IsPersistent() ? counts.stored : counts.session);
  return counts;
}

// Lives on one sequence that may block. The databases work on a second one, as
// their native store requires.
class RecordCookieStore::Jar final : public network::mojom::AlloyCookieStore {
 public:
  explicit Jar(scoped_refptr<RecordStores> stores) : stores_(std::move(stores)) {}

  ~Jar() override {
    // Replies that are still held may only end after their pipe.
    receiver_.reset();
  }

  void Serve(std::unique_ptr<RecordSource> source,
             mojo::PendingReceiver<network::mojom::AlloyCookieStore> receiver) {
    next_pipes_.emplace_back(std::move(source), std::move(receiver));
    ServeNext();
  }

  // network::mojom::AlloyCookieStore:
  void Load(LoadCallback reply) override {
    load_all_ = std::move(reply);
    std::vector<std::string> domains, damaged;
    if (stores_->DomainsWithFile(StorePurpose::kCookies, kCookieFile, &domains, &damaged) != FileStatus::kOk) {
      // Locked or damaged: there is no answer.
      unanswered_ = true;
      return;
    }
    to_load_.assign(domains.begin(), domains.end());
    for (const auto& domain : damaged) damaged_.try_emplace(domain, Damage::kFound);
    // Behind messages that have arrived: the page that caused this load asks for
    // its own site right after it.
    base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&Jar::LoadNext, weak_factory_.GetWeakPtr()));
  }
  void LoadForKey(const std::string& key, LoadForKeyCallback reply) override {
    const auto domain = DomainForHost(key);
    if (const auto loaded = loaded_.find(domain); loaded != loaded_.end()) {
      std::move(reply).Run(std::move(loaded->second));
      loaded_.erase(loaded);
      return;
    }
    if (domain.empty() || answered_.contains(domain)) {
      std::move(reply).Run({});
      return;
    }
    auto& site = sites_[domain];
    site.replies.push_back(std::move(reply));
    if (damaged_.contains(domain)) Settle(domain);
    else Read(domain, site);
  }
  void Add(const net::CanonicalCookie& cookie) override { Change(Operation::kAdd, cookie); }
  void UpdateAccessTime(const net::CanonicalCookie& cookie) override {
    Change(Operation::kUpdateAccessTime, cookie);
  }
  void Delete(const net::CanonicalCookie& cookie) override { Change(Operation::kDelete, cookie); }
  void Flush(FlushCallback reply) override {
    FlushThen(base::BindOnce(&Jar::AnswerFlush, base::Unretained(this), std::move(reply)));
  }

  void LeaveOut(const std::string& domain) {
    damaged_[domain] = Damage::kRefused;
    Settle(domain);
  }
  void Readmit(const std::string& domain) {
    damaged_.erase(domain);
    Settle(domain);
  }

 private:
  using Operation = net::AlloyCookieOperation;
  using Changes = net::AlloyCookieChanges;
  // Gets whether every change is saved.
  using Flushed = base::OnceCallback<void(bool)>;
  // What is known of a site whose record is damaged.
  enum class Damage { kFound, kRefused };
  struct PendingFlush {
    Flushed done;
    // Sites whose changes wait for their database since before this flush.
    std::set<std::string> opening;
  };
  struct Site {
    // Distinguishes this attempt from an earlier one for the same domain.
    uint64_t id = 0;
    bool opening = false;
    // Cookies are being read, for `replies` or for Load().
    bool loading = false;
    bool changed = false;
    bool saving = false;
    uint64_t last_use = 0;
    // Waiting for the database.
    Changes changes;
    // Given to the database since its last complete save, in order. A running save
    // covers the first ones.
    Changes unsaved;
    size_t covered = 0;
    // A full disk refused some of them, and nobody knows which. The next save
    // starts with all of them again.
    bool refused = false;
    std::vector<LoadForKeyCallback> replies;
    RecordCapability record;
    scoped_refptr<net::SQLitePersistentCookieStore> store;
  };

  Site* Find(const std::string& domain, uint64_t id) {
    const auto site = sites_.find(domain);
    return site != sites_.end() && site->second.id == id ? &site->second : nullptr;
  }

  void Change(Operation operation, const net::CanonicalCookie& cookie) {
    const auto domain = RecordDomainForCookie(cookie);
    // What a damaged site had stored stays as it is.
    if (domain.empty() || damaged_.contains(domain)) return;
    auto& site = sites_[domain];
    if (site.store) {
      Apply(site, operation, cookie);
      return;
    }
    net::KeepLastAlloyCookieState(site.changes, 0, operation, cookie);
    if (!site.opening) Open(domain, site);
  }

  void Apply(Site& site, Operation operation, const net::CanonicalCookie& cookie) {
    Write(site, operation, cookie);
    net::KeepLastAlloyCookieState(site.unsaved, site.covered, operation, cookie);
    site.last_use = ++uses_;
    SaveSoon(site);
  }
  void SaveSoon(Site& site) {
    site.changed = true;
    if (!save_timer_.IsRunning())
      save_timer_.Start(FROM_HERE, kSaveDelay, base::BindOnce(&Jar::OnSaveDelay, base::Unretained(this)));
  }
  static void Write(Site& site, Operation operation, const net::CanonicalCookie& cookie) {
    switch (operation) {
      case Operation::kAdd: site.store->AddCookie(cookie); break;
      case Operation::kUpdateAccessTime: site.store->UpdateCookieAccessTime(cookie); break;
      case Operation::kDelete: site.store->DeleteCookie(cookie); break;
    }
  }
  // Part of `changes` may already be in the database. That does no harm: an addition
  // replaces. The database can commit between any two of them.
  static void Repeat(Site& site, const Changes& changes) {
    for (const auto& [operation, cookie] : net::AlloyCookieEndState(changes))
      Write(site, operation, cookie);
  }
  void OnSaveDelay() {
    OpenWaiting();
    Save();
  }
  // Changes stay when a full disk did not even let their database open.
  void OpenWaiting() {
    for (auto& [domain, site] : sites_)
      if (!site.store && !site.opening && !site.changes.empty()) Open(domain, site);
  }
  void OnDiskFull(const std::string& domain, uint64_t id) {
    if (auto* site = Find(domain, id)) site->refused = true;
  }

  void Read(const std::string& domain, Site& site) {
    if (site.store) LoadFrom(domain, site);
    else if (!site.opening) Open(domain, site);
  }
  void LoadFrom(const std::string& domain, Site& site) {
    if (std::exchange(site.loading, true)) return;
    site.store->Load(base::BindOnce(&Jar::OnLoaded, weak_factory_.GetWeakPtr(), domain, site.id),
                     net::NetLogWithSource());
  }

  bool HasDatabase(const std::string& domain) {
    const GURL url = RecordPrincipalForHost(domain);
    return stores_->HasFile(url, url::Origin::Create(url), StorePurpose::kCookies, kCookieFile) !=
           FileStatus::kNotFound;
  }

  void Open(const std::string& domain, Site& site) {
    site.id = ++uses_;
    site.opening = true;
    const GURL url = RecordPrincipalForHost(domain);
    const auto origin = url::Origin::Create(url);
    const bool create = std::ranges::any_of(site.changes,
        [](const auto& change) { return change.first == Operation::kAdd; });
    if (!create) {
      // A site without cookies costs no database.
      const auto status = stores_->HasFile(url, origin, StorePurpose::kCookies, kCookieFile);
      if (status != FileStatus::kOk) {
        base::SequencedTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE,
            base::BindOnce(&Jar::OnOpened, weak_factory_.GetWeakPtr(), domain, site.id, status, nullptr));
        return;
      }
    }
    stores_->Open(url, origin, StorePurpose::kCookies,
        create ? RecordStores::Admission::kCreate : RecordStores::Admission::kExisting,
        base::BindOnce(&Jar::OnAskedToClose, weak_factory_.GetWeakPtr(), domain, site.id),
        base::BindOnce(&Jar::OnOpened, weak_factory_.GetWeakPtr(), domain, site.id), source_.get());
  }

  void OnOpened(const std::string& domain, uint64_t id, FileStatus status,
                scoped_refptr<RecordShard> shard) {
    auto* site = Find(domain, id);
    if (!site) return;
    site->opening = false;
    if (status == FileStatus::kOk) {
      Use(domain, *site, std::move(shard));
    } else if (status == FileStatus::kNotFound && std::ranges::any_of(site->changes,
                   [](const auto& change) { return change.first == Operation::kAdd; })) {
      // The first cookie of the site arrived after the question was asked.
      Open(domain, *site);
      return;
    } else if (status == FileStatus::kNoSpace &&
               ((site->replies.empty() && loading_all_ != domain) || !HasDatabase(domain))) {
      // The changes wait for the next save, flush or change.
      Answer(domain, *site, {});
    } else if (status == FileStatus::kNotFound || status == FileStatus::kBusy) {
      // No cookies, or a record whose key is already destroyed. Its changes go
      // with it: they must not start a new record.
      site->changes.clear();
      Answer(domain, *site, {});
      Forget(domain);
    } else if (stores_->IsDamageOfSite(status)) {
      OnDamaged(domain);
      return;
    } else {
      LeaveUnanswered(domain);
    }
    OpenEnded(domain);
    LoadNext();
  }

  void OnDamaged(const std::string& domain) {
    // One that is refused already stays so.
    damaged_.try_emplace(domain, Damage::kFound);
    Settle(domain);
  }

  // The one place that says what becomes of a damaged site and of whoever has asked for
  // its cookies, after each event: the damage is found, all its requests are refused, or
  // its record is deleted. The events can come in any order, and again for a new record.
  void Settle(const std::string& domain) {
    std::vector<LoadForKeyCallback> held;
    if (const auto found = sites_.find(domain); found != sites_.end()) {
      held = std::move(found->second.replies);
      // With its database and its changes, so that nothing which these still report, or
      // an attempt to open them, is taken for news of what comes next.
      sites_.erase(found);
    }
    if (loading_all_ == domain) loading_all_.clear();
    if (const auto damage = damaged_.find(domain); damage == damaged_.end()) {
      // Its record is gone. The questions are still there, now about the new one.
      if (!held.empty()) {
        auto& site = sites_[domain];
        site.replies = std::move(held);
        Read(domain, site);
      }
    } else if (damage->second == Damage::kFound) {
      // They wait. An empty answer would send requests that look signed out.
      if (!held.empty()) sites_[domain].replies = std::move(held);
    } else {
      answered_.insert(domain);
      loaded_.erase(domain);
      for (auto& reply : held) std::move(reply).Run({});
    }
    OpenEnded(domain);
    LoadNext();
  }

  void Use(const std::string& domain, Site& site, scoped_refptr<RecordShard> shard) {
    auto runner = base::SequencedTaskRunner::GetCurrentDefault();
    site.record = shard->capability();
    site.last_use = ++uses_;
    site.store = base::MakeRefCounted<net::SQLitePersistentCookieStore>(
        base::FilePath("/").AppendASCII(kCookieFile), runner, database_runner_,
        /*restore_old_session_cookies=*/false, nullptr, /*enable_exclusive_access=*/false,
        base::MakeRefCounted<CookieFiles>(std::move(shard), base::BindPostTask(runner,
            base::BindOnce(&Jar::OnFailed, weak_factory_.GetWeakPtr(), domain, site.id)),
            base::BindPostTask(runner,
                base::BindRepeating(&Jar::OnDiskFull, weak_factory_.GetWeakPtr(), domain, site.id))));
    if (!site.replies.empty() || loading_all_ == domain) {
      LoadFrom(domain, site);
    } else {
      // Changes are only written to a database that has been opened by a load.
      site.store->LoadCookiesForKey(std::string(), base::DoNothing());
    }
    const bool refused = std::exchange(site.refused, false);
    if (!refused && site.changes.empty()) return;
    site.unsaved = std::exchange(site.changes, {});
    Repeat(site, site.unsaved);
    SaveSoon(site);
    // Refused before: saved on the occasion that opened the database again. The timer
    // alone would try for ever while the disk is full.
    if (refused) Save();
  }

  void OnLoaded(const std::string& domain, uint64_t id,
                std::vector<std::unique_ptr<net::CanonicalCookie>> loaded) {
    auto* site = Find(domain, id);
    if (!site) return;
    site->loading = false;
    Cookies cookies;
    cookies.reserve(loaded.size());
    for (auto& cookie : loaded) cookies.push_back(std::move(*cookie));
    Answer(domain, *site, std::move(cookies));
    CloseIdle();
    LoadNext();
  }

  // Hands out the cookies of a site once: to the first question about it, or to
  // the answer of Load().
  void Answer(const std::string& domain, Site& site, Cookies cookies) {
    const bool for_all = loading_all_ == domain;
    if (for_all) loading_all_.clear();
    if (site.replies.empty() && !for_all) return;
    answered_.insert(domain);
    if (site.replies.empty()) {
      if (!cookies.empty()) loaded_.emplace(domain, std::move(cookies));
      return;
    }
    for (auto& reply : std::exchange(site.replies, {})) {
      std::move(reply).Run(std::move(cookies));
      cookies = {};
    }
  }

  // One site at a time, so that a page never waits for more than one other site.
  void LoadNext() {
    if (!load_all_ || unanswered_ || !loading_all_.empty()) return;
    while (!to_load_.empty()) {
      auto domain = std::move(to_load_.front());
      to_load_.pop_front();
      if (answered_.contains(domain) || damaged_.contains(domain)) continue;
      auto& site = sites_[domain];
      if (!site.replies.empty()) continue;
      loading_all_ = domain;
      Read(domain, site);
      return;
    }
    // The jar takes this answer as complete, so no site may still be on its way, and a
    // damaged one has to be refused by then.
    if (std::ranges::any_of(damaged_, [](const auto& entry) { return entry.second == Damage::kFound; }))
      return;
    if (std::ranges::any_of(sites_, [](const auto& entry) { return !entry.second.replies.empty(); }))
      return;
    Cookies all;
    for (auto& [domain, cookies] : std::exchange(loaded_, {}))
      std::ranges::move(cookies, std::back_inserter(all));
    std::move(load_all_).Run(std::move(all));
  }

  // The profile closes because of an error, or it is locked already. The pipe
  // ends with its context, and until then nobody is told that a site is empty.
  void LeaveUnanswered(const std::string& domain) {
    unanswered_ = true;
    auto& site = sites_[domain];
    std::ranges::move(site.replies, std::back_inserter(abandoned_));
    Forget(domain);
  }

  // Closes the database, if there is one. The native store saves first.
  void Forget(const std::string& domain) { sites_.erase(domain); }

  void OnFailed(const std::string& domain, uint64_t id, FileStatus status) {
    if (auto* site = Find(domain, id)) {
      const bool only_changes = site->replies.empty() && loading_all_ != domain;
      if (stores_->IsDamageOfSite(status)) {
        OnDamaged(domain);
        return;
      }
      if (IsAdmissionRefusal(status)) Reopen(domain, *site);
      else if (status == FileStatus::kNoSpace && (only_changes || !HasDatabase(domain)))
        CloseUntilRoom(domain, *site);
      else LeaveUnanswered(domain);
    }
    OpenEnded(domain);
  }

  // The record was locked or deleted below an open database. Asking again tells
  // which: a deleted record has no cookies, a locked one gives no answer.
  void Reopen(const std::string& domain, Site& site) {
    site.store = nullptr;
    site.loading = site.changed = site.saving = site.refused = false;
    site.unsaved.clear();
    site.covered = 0;
    if (site.replies.empty() && loading_all_ != domain) Forget(domain);
    else Open(domain, site);
  }

  // A database that a full disk broke while it was being set up.
  // What asks for its cookies hears that none are stored.
  void CloseUntilRoom(const std::string& domain, Site& site) {
    site.store = nullptr;
    site.loading = site.changed = site.saving = false;
    site.changes = std::exchange(site.unsaved, {});
    site.covered = 0;
    site.refused = true;
    Answer(domain, site, {});
  }

  void OnAskedToClose(const std::string& domain, uint64_t id) {
    auto* site = Find(domain, id);
    if (!site || !site->store) return;
    if (!site->record.active()) Reopen(domain, *site);
    // A lock. Messages may still be in the pipe; the stores close after the last.
    else if (receiver_.is_bound()) Save();
  }

  // An answer says that the changes are saved. Without that there is none: the profile
  // closes, and the pipe ends with it.
  void AnswerFlush(FlushCallback reply, bool saved) {
    if (saved) std::move(reply).Run();
    else unsaved_flushes_.push_back(std::move(reply));
  }

  // Runs `done` once every change that has arrived so far is saved, or cannot be.
  void FlushThen(Flushed done) {
    OpenWaiting();
    PendingFlush flush{std::move(done)};
    for (const auto& [domain, site] : sites_)
      if (site.opening && !site.changes.empty()) flush.opening.insert(domain);
    flushes_.push_back(std::move(flush));
    Save();
  }

  void OpenEnded(const std::string& domain) {
    for (auto& flush : flushes_) flush.opening.erase(domain);
    if (std::ranges::any_of(flushes_, [](const auto& flush) { return flush.opening.empty(); })) Save();
  }

  // Every changed database commits, and one publication makes all of them last.
  // Only here do flushes end, and only those without a change that is not in it.
  // One save at a time: on a busy disk they would queue up faster than they end,
  // and a flush, on which a deletion and a lock wait, would come after all of them.
  void Save() {
    save_timer_.Stop();
    if (save_runs_) {
      save_again_ = true;
      return;
    }
    std::vector<std::string> domains;
    std::vector<scoped_refptr<net::SQLitePersistentCookieStore>> stores;
    for (auto& [domain, site] : sites_) {
      if (!site.changed) continue;
      if (std::exchange(site.refused, false)) Repeat(site, site.unsaved);
      site.changed = false;
      site.saving = true;
      site.covered = site.unsaved.size();
      domains.push_back(domain);
      stores.push_back(site.store);
    }
    std::vector<Flushed> flushes;
    std::erase_if(flushes_, [&](PendingFlush& flush) {
      if (!flush.opening.empty()) return false;
      flushes.push_back(std::move(flush.done));
      return true;
    });
    if (stores.empty()) {
      for (auto& done : flushes) std::move(done).Run(!publication_failed_);
      return;
    }
    save_runs_ = true;
    auto saved = base::BindOnce(&Jar::OnSaved, weak_factory_.GetWeakPtr(), std::move(domains),
                                std::move(flushes));
    auto publish = base::BindOnce(
        [](scoped_refptr<base::SequencedTaskRunner> runner, scoped_refptr<RecordStores> records,
           base::OnceCallback<void(FileStatus)> saved) {
          runner->PostTaskAndReplyWithResult(FROM_HERE,
              base::BindOnce(&RecordStores::Publish, records), std::move(saved));
        }, database_runner_, stores_, std::move(saved));
    auto committed = base::BarrierClosure(stores.size(), std::move(publish));
    for (const auto& store : stores) store->Flush(committed);
  }

  void OnSaved(const std::vector<std::string>& domains, std::vector<Flushed> flushes,
               FileStatus published) {
    save_runs_ = false;
    if (published != FileStatus::kOk) publication_failed_ = true;
    for (const auto& domain : domains)
      if (const auto found = sites_.find(domain); found != sites_.end()) {
        auto& site = found->second;
        site.saving = false;
        // After a refusal everything stays for the next save, whenever that is: a
        // full disk is no reason to try again by itself.
        if (site.refused || publication_failed_) site.changed = !!site.store;
        else site.unsaved.erase(site.unsaved.begin(), site.unsaved.begin() + site.covered);
        site.covered = 0;
      }
    CloseIdle();
    for (auto& done : flushes) std::move(done).Run(!publication_failed_);
    if (std::exchange(save_again_, false)) Save();
  }

  // Databases that have been published close without writing anything.
  void CloseIdle() {
    std::vector<std::pair<uint64_t, std::string>> idle;
    for (const auto& [domain, site] : sites_)
      if (site.store && !site.loading && !site.changed && !site.saving)
        idle.emplace_back(site.last_use, domain);
    if (idle.size() <= kIdleStores) return;
    std::ranges::sort(idle);
    idle.resize(idle.size() - kIdleStores);
    for (const auto& [use, domain] : idle) Forget(domain);
  }

  void ServeNext() {
    if (source_ || next_pipes_.empty()) return;
    source_ = std::move(next_pipes_.front().first);
    receiver_.Bind(std::move(next_pipes_.front().second));
    next_pipes_.pop_front();
    receiver_.set_disconnect_handler(base::BindOnce(&Jar::OnDisconnected, base::Unretained(this)));
  }

  // Every message of this pipe has been handled. Its changes are saved, and only
  // then can the next pipe load.
  void OnDisconnected() {
    receiver_.reset();
    load_all_.Reset();
    abandoned_.clear();
    unsaved_flushes_.clear();
    to_load_.clear();
    loading_all_.clear();
    loaded_.clear();
    answered_.clear();
    for (auto& [domain, site] : sites_) site.replies.clear();
    flushes_.clear();
    // Whatever comes of it: there is nobody left who could send the changes again.
    FlushThen(base::IgnoreArgs<bool>(base::BindOnce(&Jar::OnDrained, weak_factory_.GetWeakPtr())));
  }
  void OnDrained() {
    sites_.clear();
    unanswered_ = false;
    // The databases hold their leases until they are closed.
    source_ = nullptr;
    ServeNext();
  }

  const scoped_refptr<RecordStores> stores_;
  const scoped_refptr<base::SequencedTaskRunner> database_runner_ = MakeRunner();
  std::deque<std::pair<std::unique_ptr<RecordSource>,
                       mojo::PendingReceiver<network::mojom::AlloyCookieStore>>> next_pipes_;

  // Sites whose record is closed for damage, until it is deleted. Only Settle() acts on it.
  std::map<std::string, Damage> damaged_;

  // Of the current pipe.
  std::unique_ptr<RecordSource> source_;
  LoadCallback load_all_;
  std::deque<std::string> to_load_;
  // The site that Load() waits for.
  std::string loading_all_;
  // Read for Load(), and not handed out yet.
  std::map<std::string, Cookies> loaded_;
  std::set<std::string> answered_;
  bool unanswered_ = false;
  std::vector<LoadForKeyCallback> abandoned_;
  mojo::Receiver<network::mojom::AlloyCookieStore> receiver_{this};

  std::map<std::string, Site> sites_;
  std::vector<PendingFlush> flushes_;
  // Of the current pipe, never answered.
  std::vector<FlushCallback> unsaved_flushes_;
  // The files accept nothing after that, until the profile is opened again.
  bool publication_failed_ = false;
  bool save_runs_ = false;
  // Something asked for a save while one was running.
  bool save_again_ = false;
  uint64_t uses_ = 0;
  base::OneShotTimer save_timer_;
  base::WeakPtrFactory<Jar> weak_factory_{this};
};

RecordCookieStore::RecordCookieStore(scoped_refptr<RecordStores> stores)
    : stores_(std::move(stores)), jar_(MakeRunner(), stores_) {}
RecordCookieStore::~RecordCookieStore() = default;

mojo::PendingRemote<network::mojom::AlloyCookieStore> RecordCookieStore::Bind() {
  mojo::PendingRemote<network::mojom::AlloyCookieStore> remote;
  auto source = stores_->AddSource(StorePurpose::kCookies);
  if (source)
    jar_.AsyncCall(&Jar::Serve).WithArgs(std::move(source), remote.InitWithNewPipeAndPassReceiver());
  return remote;
}

void RecordCookieStore::LeaveOut(const std::string& domain, base::OnceClosure done) {
  jar_.AsyncCall(&Jar::LeaveOut).WithArgs(domain).Then(std::move(done));
}
void RecordCookieStore::Readmit(const std::string& domain) {
  jar_.AsyncCall(&Jar::Readmit).WithArgs(domain);
}

void SetRecordCookieStore(NativeProfileConfiguration& configuration,
                          scoped_refptr<RecordCookieStore> cookies) {
  CHECK(cookies);
  configuration.SetConsumerData(&kRecordCookies, std::make_unique<CookiesData>(std::move(cookies)));
}
scoped_refptr<RecordCookieStore> GetRecordCookieStore(
    const NativeProfileConfiguration& configuration) {
  const auto* data = static_cast<const CookiesData*>(configuration.GetConsumerData(&kRecordCookies));
  return data ? data->cookies : nullptr;
}

}  // namespace alloy::site_records
