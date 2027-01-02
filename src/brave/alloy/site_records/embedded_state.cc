// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/site_records/embedded_state.h"

#include <algorithm>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include "base/check.h"
#include "base/functional/bind.h"
#include "base/time/time.h"

namespace alloy::site_records {
namespace {

void RetireStates(std::vector<scoped_refptr<EmbeddedState>> states) {
  for (const auto& state : states) {
    state->RevokeAdmission();
  }
  for (const auto& state : states) {
    state->Retire();
  }
}

class ProjectedPolicy final : public EmbeddedFirstPartyPolicy {
 public:
  explicit ProjectedPolicy(Predicate predicate)
      : predicate_(std::move(predicate)) {
    CHECK(predicate_);
  }
  bool IsConsideredFirstParty(const GURL& outer,
                              const GURL& embedded) const override {
    return predicate_.Run(outer, embedded);
  }

 private:
  const Predicate predicate_;
};

}  // namespace

std::unique_ptr<EmbeddedFirstPartyPolicy> EmbeddedFirstPartyPolicy::Bind(
    Predicate predicate) {
  return std::make_unique<ProjectedPolicy>(std::move(predicate));
}

EmbeddedState::EmbeddedState(base::UnguessableToken profile)
    : issuer_(profile,
              base::UnguessableToken::Create(),
              base::UnguessableToken::Create(),
               StorageMode::kMemory) {}

EmbeddedState::EmbeddedState(const RecordCapability& profile_settings)
    : issuer_(profile_settings, base::UnguessableToken::Create(),
              base::UnguessableToken::Create(), StorageMode::kMemory) {}

EmbeddedState::~EmbeddedState() {
  Retire();
}

RecordCapability EmbeddedState::Capability(StorePurpose purpose) const {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  // A jar never owns profile settings, top-level history or visited links.
  if (IsProfileStorePurpose(purpose) || purpose == StorePurpose::kHistory ||
      purpose == StorePurpose::kVisitedLinks) {
    return {};
  }
  return issuer_.Issue(purpose);
}

KeyedService* EmbeddedState::GetOrCreateService(const void* type,
                                                StorePurpose purpose,
                                                ServiceFactory factory,
                                                const void* native_instance) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto capability = Capability(purpose);
  if (!capability.Allows(purpose, StorageAccess::kWriteMemory)) {
    return nullptr;
  }
  CHECK(type);
  const ServiceKey key{type, native_instance};
  auto [slot, created] = services_.try_emplace(key, ServiceEntry{purpose, {}});
  if (!created) {
    CHECK(slot->second.purpose == purpose);
    return slot->second.service.get();
  }
  // The native constructor may invoke callbacks. Hold this scope through them,
  // recheck the original authority, and never install into a retired owner.
  scoped_refptr<EmbeddedState> lease(this);
  auto service = std::move(factory).Run(capability);
  if (!capability.active()) {
    if (service) {
      service->Shutdown();
    }
    return nullptr;
  }
  if (!service) {
    services_.erase(key);
    return nullptr;
  }
  // Retire() is the only operation that can remove this reserved slot, and
  // the original generation check above excludes that transition.
  slot = services_.find(key);
  CHECK(slot != services_.end());
  slot->second.service = std::move(service);
  return slot->second.service.get();
}

void EmbeddedState::RevokeAdmission() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  issuer_.Revoke();
}

void EmbeddedState::Retire() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  RevokeAdmission();
  // Detach before native callbacks, so reentry cannot rediscover a
  // shutting-down instance. Already-issued capabilities are revoked before any
  // callback runs.
  auto services = std::move(services_);
  services_.clear();
  for (auto& [type, entry] : services) {
    if (entry.service) {
      entry.service->Shutdown();
    }
  }
}

EmbeddedStateRegistry::EmbeddedStateRegistry(
    base::UnguessableToken profile,
    StorageMode mode,
    EmbeddedStateScope scope,
    std::unique_ptr<EmbeddedFirstPartyPolicy> policy,
    std::optional<RecordCapability> profile_settings,
    base::RepeatingCallback<bool(const url::Origin&)> record_admitted)
    : profile_(profile),
      mode_(mode),
      scope_(scope),
      policy_(std::move(policy)),
      profile_settings_(std::move(profile_settings)),
      record_admitted_(std::move(record_admitted)) {
  CHECK(!profile_.is_empty());
  CHECK(scope_ == EmbeddedStateScope::kPerOuterSite ||
        scope_ == EmbeddedStateScope::kPerTab);
}

bool EmbeddedStateRegistry::AnyOwns(const Targets& targets, const url::Origin& origin) {
  return std::ranges::any_of(targets, [&](const auto& entry) { return entry.second.Owns(origin); });
}

EmbeddedStateRegistry::~EmbeddedStateRegistry() {
  Shutdown();
}

EmbeddedStateRegistry::ScopeKey EmbeddedStateRegistry::Key(
    base::UnguessableToken tab,
    const std::string& outer_site) const {
  return {outer_site, scope_ == EmbeddedStateScope::kPerTab
                          ? tab
                          : base::UnguessableToken()};
}

void EmbeddedStateRegistry::CommitOuterSite(
    base::UnguessableToken tab,
    const GURL& document_url,
    const url::Origin& document_origin) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  CHECK(!tab.is_empty());
  if (closed_) {
    return;
  }
  const auto site = RecordDomainForPrincipal(document_url, document_origin);
  const auto owner = site.empty() ? url::Origin() : document_origin;
  if (AnyOwns(revoking_, owner)) {
    return;
  }
  auto existing = tabs_.find(tab);
  if (existing != tabs_.end() && existing->second.site == site) {
    existing->second.url = document_url;
    existing->second.origin = document_origin;
    return;
  }
  const auto operation = base::UnguessableToken::Create();
  pending_commits_[tab] = {operation, owner};
  auto alive = weak_factory_.GetWeakPtr();
  RemoveTab(tab);
  if (!alive || closed_) {
    return;
  }
  const auto pending = pending_commits_.find(tab);
  if (pending == pending_commits_.end() ||
      pending->second.operation != operation) {
    return;
  }
  pending_commits_.erase(pending);
  if (site.empty()) {
    return;
  }
  tabs_[tab] = {site, base::UnguessableToken::Create(), document_url, document_origin};
  if (auto entry = scopes_.find(Key(tab, site)); entry != scopes_.end()) {
    entry->second->keepalive.Stop();
  }
}

void EmbeddedStateRegistry::CloseTab(base::UnguessableToken tab) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  pending_commits_.erase(tab);
  RemoveTab(tab);
}

void EmbeddedStateRegistry::RemoveTab(base::UnguessableToken tab) {
  auto found = tabs_.find(tab);
  if (found == tabs_.end()) {
    return;
  }
  const auto key = Key(tab, found->second.site);
  tabs_.erase(found);
  auto scope = scopes_.find(key);
  if (scope == scopes_.end()) {
    return;
  }
  if (scope_ == EmbeddedStateScope::kPerTab) {
    Retire(key);
    return;
  }
  for (const auto& [other, owner] : tabs_) {
    if (owner.site == key.outer_site) {
      return;
    }
  }
  scope->second->keepalive.Start(
      FROM_HERE, base::Seconds(30),
      base::BindOnce(&EmbeddedStateRegistry::Retire, weak_factory_.GetWeakPtr(),
                     key));
}

EmbeddedStateRegistry::Resolution EmbeddedStateRegistry::Resolve(
    base::UnguessableToken tab,
    const GURL& frame_url,
    const url::Origin& frame_origin) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (closed_ || mode_ == StorageMode::kStateless) {
    return {};
  }
  auto outer = tabs_.find(tab);
  const auto frame_site = RecordDomainForPrincipal(frame_url, frame_origin);
  if (outer == tabs_.end() || frame_site.empty()) {
    return {};
  }
  const auto outer_site = outer->second.site;
  const auto outer_origin = outer->second.origin;
  if (AnyOwns(revoking_, frame_origin) || AnyOwns(revoking_, outer_origin)) {
    return {};
  }
  if (frame_site == outer_site) {
    return ResolveFirstParty(frame_url, frame_origin);
  }
  auto alive = weak_factory_.GetWeakPtr();
  const auto generation = outer->second.generation;
  const auto outer_url = outer->second.url;
  const auto operation = base::UnguessableToken::Create();
  pending_resolutions_.emplace(operation, PendingResolution{outer_origin, frame_origin});
  const bool listed =
      policy_ && policy_->IsConsideredFirstParty(outer_url, frame_url);
  // A native policy reader must not carry an old frame decision across a
  // synchronous navigation, tab close or context shutdown.
  if (!alive || closed_) {
    return {};
  }
  if (!pending_resolutions_.erase(operation)) {
    return {};
  }
  const auto current = tabs_.find(tab);
  if (current == tabs_.end() || current->second.generation != generation) {
    return {};
  }
  if (listed) {
    auto result = ResolveFirstParty(frame_url, frame_origin);
    result.considered_first_party = result.backing == Backing::kRealSite;
    return result;
  }
  const auto key = Key(tab, outer_site);
  auto [entry, created] = scopes_.try_emplace(key);
  if (created) {
    entry->second = std::make_unique<Entry>();
  }
  auto& owned = entry->second->sites[frame_site];
  auto& state = owned.state;
  if (!state || !state->Capability(StorePurpose::kDomStorage).active()) {
    state = base::MakeRefCounted<EmbeddedState>(profile_);
    owned.origin = frame_origin;
  }
  return {Backing::kTemporary, state};
}

EmbeddedStateRegistry::Resolution EmbeddedStateRegistry::ResolveFirstParty(
    const GURL& url, const url::Origin& origin) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto site = RecordDomainForPrincipal(url, origin);
  if (closed_ || mode_ == StorageMode::kStateless || site.empty() ||
      AnyOwns(retiring_first_party_, origin) ||
      (record_admitted_ && !record_admitted_.Run(origin)) ||
      (profile_settings_ && !profile_settings_->active())) {
    return {.temporary_admission_closed = true};
  }
  auto& owned = first_party_[site];
  auto& state = owned.state;
  if (!state) {
    owned.origin = origin;
    state = profile_settings_ ? base::MakeRefCounted<EmbeddedState>(*profile_settings_)
                              : base::MakeRefCounted<EmbeddedState>(profile_);
  }
  return {.backing = Backing::kRealSite,
          .first_party = state->Capability(StorePurpose::kDocumentWorkingState),
          .first_party_state = state};
}

base::OnceClosure EmbeddedStateRegistry::BeginFirstPartyRetirement(
    const net::AlloyNetworkRecordTarget& target) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto operation = base::UnguessableToken::Create();
  retiring_first_party_.emplace(operation, target);
  // Detach/revoke before any native callbacks. No old selection can resolve
  // a replacement lease, and new selections remain closed until publication.
  std::vector<scoped_refptr<EmbeddedState>> retired;
  std::erase_if(first_party_, [&](auto& entry) {
    if (!target.Owns(entry.second.origin)) return false;
    retired.push_back(std::move(entry.second.state));
    return true;
  });
  auto publication = base::BindOnce([](base::WeakPtr<EmbeddedStateRegistry> owner,
                           base::UnguessableToken operation) {
    if (owner) owner->retiring_first_party_.erase(operation);
  }, weak_factory_.GetWeakPtr(), operation);
  RetireStates(std::move(retired));
  return publication;
}

void EmbeddedStateRegistry::Revoke(const net::AlloyNetworkRecordTarget& target) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (closed_) {
    return;
  }
  const auto operation = base::UnguessableToken::Create();
  revoking_.emplace(operation, target);
  std::erase_if(pending_resolutions_, [&](const auto& pending) {
    return target.Owns(pending.second.outer) || target.Owns(pending.second.frame);
  });
  std::erase_if(pending_commits_,
                [&](const auto& pending) { return target.Owns(pending.second.origin); });
  // A scope goes with its outer site. Its key has only the name, which the tabs and the
  // states in it know better.
  std::set<std::string> outer_sites;
  target.Match([&](const std::string& domain) { outer_sites.insert(domain); },
               [&] {
                 for (const auto& [key, entry] : scopes_) outer_sites.insert(key.outer_site);
                 for (const auto& [tab, owner] : tabs_)
                   if (!target.Owns(owner.origin)) outer_sites.erase(owner.site);
               });
  std::erase_if(tabs_, [&](const auto& tab) { return target.Owns(tab.second.origin); });
  std::vector<scoped_refptr<EmbeddedState>> retired;
  for (auto scope = scopes_.begin(); scope != scopes_.end();) {
    const bool whole = outer_sites.contains(scope->first.outer_site);
    if (whole) scope->second->keepalive.Stop();
    std::erase_if(scope->second->sites, [&](auto& entry) {
      if (!whole && !target.Owns(entry.second.origin)) return false;
      retired.push_back(std::move(entry.second.state));
      return true;
    });
    if (whole) scope = scopes_.erase(scope);
    else ++scope;
  }
  // Every matching native graph has been detached, and every issuer is revoked
  // before callbacks. No callback can re-admit the same site during this
  // barrier.
  auto alive = weak_factory_.GetWeakPtr();
  RetireStates(std::move(retired));
  if (alive) {
    revoking_.erase(operation);
  }
}

void EmbeddedStateRegistry::Retire(const ScopeKey& key) {
  auto found = scopes_.find(key);
  if (found == scopes_.end()) {
    return;
  }
  auto entry = std::move(found->second);
  scopes_.erase(found);
  entry->keepalive.Stop();
  std::vector<scoped_refptr<EmbeddedState>> retired;
  for (auto& [site, owned] : entry->sites) {
    retired.push_back(std::move(owned.state));
  }
  RetireStates(std::move(retired));
}

void EmbeddedStateRegistry::Shutdown() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (closed_) {
    return;
  }
  closed_ = true;
  auto first_party = std::move(first_party_);
  first_party_.clear();
  for (auto& [domain, owned] : first_party) owned.state->RevokeAdmission();
  retiring_first_party_.clear();
  weak_factory_.InvalidateWeakPtrs();
  tabs_.clear();
  pending_commits_.clear();
  pending_resolutions_.clear();
  revoking_.clear();
  auto scopes = std::move(scopes_);
  scopes_.clear();
  std::vector<scoped_refptr<EmbeddedState>> retired;
  for (auto& [domain, owned] : first_party) retired.push_back(std::move(owned.state));
  for (auto& [key, entry] : scopes) {
    entry->keepalive.Stop();
    for (auto& [site, owned] : entry->sites) {
      retired.push_back(std::move(owned.state));
    }
  }
  RetireStates(std::move(retired));
}

}  // namespace alloy::site_records
