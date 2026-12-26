// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/providers.h"
#include "brave/alloy/guest/session/extensions.h"
#include <atomic>
#include <limits>
#include <utility>

namespace alloy::guest {
struct Providers::Pending {
  Owner owner;
  ProviderReply reply;
  bool view_scoped = false;
  std::atomic<bool> receipt_admitted{false};
};
struct Providers::Lifetime {
  Providers* owner;
};

Providers::Providers(Owns owns, Current current, Post post)
    : owns_(std::move(owns)),
      current_(std::move(current)),
      post_(std::move(post)),
      lifetime_(std::make_shared<Lifetime>(Lifetime{this})) {
  providers_.emplace(Feature::kLinuxLock, LinuxLockProvider());
  providers_.emplace(Feature::kStream, StreamProvider());
  providers_.emplace(Feature::kMedia, MediaProvider());
  providers_.emplace(Feature::kIntegration, IntegrationProvider());
  providers_.emplace(Feature::kAccessibility, AccessibilityProvider());
  providers_.emplace(Feature::kNamespaceLock, NamespaceLockProvider());
  providers_.emplace(Feature::kCapture, CaptureProvider());
  providers_.emplace(Feature::kGuard, Provider{});
  providers_.emplace(Feature::kStatus, Provider{});
  providers_.emplace(Feature::kDevTools, DevToolsProvider());
  providers_.emplace(Feature::kCertificates, Provider{});
}
Providers::~Providers() {
  Close();
  lifetime_->owner = nullptr;
}
bool Providers::Install(Feature feature, Provider provider) {
  if (admitted_ || closed_ || !providers_.contains(feature))
    return false;
  providers_[feature] = std::move(provider);
  return true;
}
void Providers::Admit() { admitted_ = !closed_; }
bool Providers::Available(Feature feature) const {
  auto found = providers_.find(feature);
  return !closed_ && found != providers_.end() && found->second.available();
}
void Providers::Invoke(Feature feature, Owner owner, const std::string& operation,
                         const std::string& payload, ProviderReply reply,
                         DeliveryCheck check, base::ScopedFD resource) {
  if (!reply)
    return;
  const bool release = operation == "@release";
  // A binding-level call belongs to the view, not to a document. It never
  // pairs with a delivery check; only a view-scoped capture resource (the
  // playout reference's ring) pairs with a resource.
  const bool view_scoped =
      !check && IsViewScopedCall(feature, operation) &&
      (!resource.is_valid() || IsCaptureResource(feature, operation));
  const bool session_scoped = IsSessionScopedCall(feature, operation);
  const auto view_owner = view_scoped ? current_(owner.view) : std::nullopt;
  const bool admitted_owner = session_scoped
      ? owner == Owner{} && !release && !check && !resource.is_valid()
      : owner.request && (release || (view_scoped ? view_owner.has_value() : owns_(owner)));
  if (closed_ || !admitted_ || !admitted_owner) {
    reply(check && admitted_ && !closed_ ? ProviderResult::kRetired : ProviderResult::kCancelled, {});
    return;
  }
  auto found = providers_.find(feature);
  if (found == providers_.end() ||
      !(release ? !!found->second.release : found->second.available()) ||
      (check && (release || !found->second.guarded_call)) ||
      (resource.is_valid() && (release || check || !found->second.resource_call))) {
    reply(ProviderResult::kUnavailable, {});
    return;
  }
  if (next_pending_ == std::numeric_limits<uint64_t>::max()) {
    reply(ProviderResult::kFailed, {});
    return;
  }
  auto pending = std::make_shared<Pending>(owner, std::move(reply), view_scoped);
  const uint64_t id = next_pending_++;
  pending_.emplace(id, pending);
  std::weak_ptr<Lifetime> lifetime = lifetime_;
  auto call = release ? found->second.release : found->second.call;
  auto guarded = found->second.guarded_call;
  auto resource_call = found->second.resource_call;
  auto post = post_;
  ProviderReply complete = [lifetime, pending, post, id, release, session_scoped, scoped = !!check]
      (ProviderResult result, std::string value) {
    post([lifetime, pending, result, id, release, session_scoped, scoped, value = std::move(value)]() mutable {
      auto live = lifetime.lock();
      if (!live || !live->owner || !pending->reply)
        return;
      auto* registry = live->owner;
      auto reply = std::exchange(pending->reply, {});
      registry->pending_.erase(id);
      const bool current = session_scoped || release || (pending->view_scoped
          ? registry->current_(pending->owner.view).has_value() : registry->owns_(pending->owner));
      if (registry->closed_ || !current) {
        result = scoped && !registry->closed_ ? ProviderResult::kRetired : ProviderResult::kCancelled;
        value.clear();
      }
      // Erase before dispatch. A callback can close/destroy this registry.
      reply(result, std::move(value));
    });
  };
  complete.receipt_admitted_ = [pending] { pending->receipt_admitted = true; };
  const Owner& target = view_owner && IsEndpointSetup(feature, operation) ? *view_owner : owner;
  if (resource.is_valid())
    resource_call(target, operation, payload, std::move(complete), std::move(resource));
  else if (check)
    guarded(target, operation, payload, std::move(complete), std::move(check));
  else
    call(target, operation, payload, std::move(complete));
}
void Providers::Cancel(const Owner& owner) {
  CancelMatching([&owner](const Pending& pending) {
    return !pending.view_scoped && pending.owner == owner;
  });
}
void Providers::CancelView(uint64_t view) {
  CancelMatching([view](const Pending& pending) { return pending.owner.view == view; });
}
void Providers::CancelMatching(const std::function<bool(const Pending&)>& matches) {
  std::vector<std::shared_ptr<Pending>> cancelled;
  for (auto found = pending_.begin(); found != pending_.end();) {
    // The native owner settles admitted actions at the epoch boundary. Do
    // not put a cancellation on the wire ahead of an already claimed receipt
    // that is still waiting behind an earlier action.
    if (matches(*found->second) && !found->second->receipt_admitted) {
      cancelled.push_back(std::move(found->second));
      found = pending_.erase(found);
    } else {
      ++found;
    }
  }
  for (auto& pending : cancelled) {
    auto reply = std::exchange(pending->reply, {});
    if (reply) reply(ProviderResult::kCancelled, {});
  }
}
void Providers::Close() {
  if (closed_)
    return;
  closed_ = true;
  // Move all owners out before callbacks. Reentrancy cannot install, admit or
  // complete an old request against a newly admitted document.
  auto pending = std::move(pending_);
  for (auto& [id, entry] : pending) {
    auto reply = std::exchange(entry->reply, {});
    if (reply)
      reply(ProviderResult::kCancelled, {});
  }
}
}  // namespace alloy::guest
