// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/session/view_referee.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <limits>
#include <tuple>
#include <utility>

#include "base/check_op.h"
#include "base/posix/eintr_wrapper.h"

namespace alloy::guest {
bool ViewReferee::OpenInputGate() {
  return OpenInputGate(pipe2);
}
bool ViewReferee::OpenInputGate(const MakePipe& make_pipe) {
  std::lock_guard lock(mutex_);
  if (closing_ || input_gate_ || input_gate_revoked_) return false;
  int ends[2];
  if (make_pipe(ends, O_CLOEXEC | O_NONBLOCK) != 0) return false;
  input_gate_.emplace(InputGate{std::make_shared<const base::ScopedFD>(ends[0]),
                                base::ScopedFD(ends[1])});
  return true;
}
std::shared_ptr<const base::ScopedFD> ViewReferee::InputGuard() const {
  std::lock_guard lock(mutex_);
  return input_gate_ ? input_gate_->read : nullptr;
}
void ViewReferee::RevokeInputGate() {
  std::lock_guard lock(mutex_);
  RevokeInputGateLocked();
}
void ViewReferee::RevokeInputGateLocked() {
  input_gate_revoked_ = true;
  if (!input_gate_) return;
  // Readers poll but never consume the byte. Signal before dropping our
  // writer so an inherited writer cannot keep queued native work live.
  // Keep our reader open through the write to avoid SIGPIPE.
  const char revoked = 1;
  (void)HANDLE_EINTR(write(input_gate_->write.get(), &revoked, sizeof(revoked)));
  input_gate_.reset();
}
bool ViewReferee::AwaitingPopupAttachment() const {
  std::lock_guard lock(mutex_);
  return awaiting_popup_attachment_;
}
bool ViewReferee::AttachPopup() {
  std::lock_guard lock(mutex_);
  if (closing_ || !awaiting_popup_attachment_) return false;
  awaiting_popup_attachment_ = false;
  return true;
}

ViewReferee::ClaimedEffect ViewReferee::WithoutResult(Effect effect) {
  if (!effect) return {};
  return [effect = std::move(effect)](const Claim& claim) { effect(claim.outcome); };
}
bool ViewReferee::KeyLess::operator()(const Key& left, const Key& right) const {
  if (work) ++work->admission_comparisons;
  const auto fields = [](const Key& key) {
    return std::tie(key.owner.view, key.owner.document, key.owner.request,
                    key.owner.generation, key.epoch, key.kind, key.id);
  };
  return fields(left) < fields(right);
}
ViewReferee::Ticket ViewReferee::AdmitLocked(Key key, ClaimedEffect effect, bool native_cleanup) {
  if (closing_ || key.owner.view != view_ ||
      next_ticket_ == std::numeric_limits<Ticket>::max()) return 0;
  if (!pending_keys_.insert(key).second) return 0;
  const Ticket ticket = next_ticket_++;
  const auto found = pending_.emplace_hint(pending_.end(), ticket,
      Entry{key, std::move(effect), {}, {}, false, native_cleanup});
  if (key.kind == Kind::kInteraction)
    ordered_interactions_.emplace_hint(ordered_interactions_.end(), ticket, found);
  return ticket;
}
ViewReferee::Ticket ViewReferee::Admit(Key key, Effect effect) {
  return AdmitWithClaim(key, WithoutResult(std::move(effect)));
}
ViewReferee::Ticket ViewReferee::AdmitWithClaim(Key key, ClaimedEffect effect) {
  std::lock_guard lock(mutex_);
  return AdmitLocked(key, std::move(effect));
}
ViewReferee::Ticket ViewReferee::AdmitCapture(Owner owner, Effect effect) {
  if (!owner.document || !owner.request || !owner.generation || !effect)
    return 0;
  // A capture snapshots its ring at retirement, not on a later receipt turn.
  return AdmitNativeCleanup({owner, 0, Kind::kCapture, 0}, std::move(effect));
}
void ViewReferee::ReceiveCaptureTerminal(const CaptureTerminal& record) const {
  DCHECK_EQ(view_, record.owner.view);
  if (capture_terminal_) capture_terminal_(record);
}
ViewReferee::Ticket ViewReferee::AdmitNativeInteraction(
    Feature feature, Key key, ClaimedEffect effect, const ProviderReply& reply) {
  if (key.kind != Kind::kInteraction || !effect) return 0;
  std::lock_guard lock(mutex_);
  const auto ticket = AdmitLocked(key, std::move(effect));
  if (ticket) {
    pending_.at(ticket).native_feature = feature;
    reply.MarkReceiptAdmitted();
  }
  return ticket;
}
ViewReferee::Ticket ViewReferee::AdmitNativeCleanup(Key key, Effect cleanup) {
  std::lock_guard lock(mutex_);
  return AdmitLocked(key, WithoutResult(std::move(cleanup)), true);
}
std::pair<ViewReferee::Ticket, ViewReferee::Ticket> ViewReferee::AdmitPair(
    Key first, Effect first_effect, Key second, Effect second_effect) {
  std::lock_guard lock(mutex_);
  return AdmitPairLocked(first, std::move(first_effect), second, std::move(second_effect));
}
std::pair<ViewReferee::Ticket, ViewReferee::Ticket> ViewReferee::AdmitFrameJoin(
    Owner owner, uint64_t epoch, uint64_t token, Effect lease_effect, Effect frame_effect) {
  std::lock_guard lock(mutex_);
  const auto pair = AdmitPairLocked({owner, epoch, Kind::kLease, token}, std::move(lease_effect),
                                    {owner, epoch, Kind::kFrame, token}, std::move(frame_effect));
  if (pair.first) {
    pending_.at(pair.first).allow_future_epoch = true;
    pending_.at(pair.second).allow_future_epoch = true;
  }
  return pair;
}
std::pair<ViewReferee::Ticket, ViewReferee::Ticket> ViewReferee::AdmitPairLocked(
    Key first, Effect first_effect, Key second, Effect second_effect) {
  const auto a = AdmitLocked(first, WithoutResult(std::move(first_effect)));
  if (!a) return {};
  const auto b = AdmitLocked(second, WithoutResult(std::move(second_effect)));
  if (!b) { ErasePendingLocked(pending_.find(a)); return {}; }
  return {a, b};
}
void ViewReferee::Deliver(Effects effects, std::function<void()> native_effect) {
  // Publish this entire ready batch to the FIFO before any call can reenter.
  for (auto& receipt : effects.receipts) receipts_.push_back(std::move(receipt));
  const bool outermost = !std::exchange(delivering_, true);
  // A commit's native effect still runs on this stack, before its receipt.
  // Lifetime cleanup also stays on this stack, while its old target lives.
  if (native_effect) native_effect();
  for (auto& cleanup : effects.cleanup) cleanup();
  if (!outermost) return;
  DrainReceipts();
  delivering_ = false;
  DrainBoundaries();
}
void ViewReferee::DrainReceipts() {
  while (!receipts_.empty()) {
    auto receipt = std::move(receipts_.front());
    receipts_.pop_front();
    receipt();
  }
}
void ViewReferee::DrainBoundaries() {
  // A boundary may settle more receipts (e.g. EndDrain). Deliver those
  // synchronously before its continuation, but don't enter another boundary.
  if (std::exchange(delivering_boundaries_, true)) return;
  while (!native_claims_ && !boundaries_.empty()) {
    auto boundary = std::move(boundaries_.front());
    boundaries_.pop_front();
    boundary();
  }
  delivering_boundaries_ = false;
}
void ViewReferee::Boundary(std::function<void()> effect) {
  std::lock_guard delivery(delivery_);
  boundaries_.push_back(std::move(effect));
  Deliver({});
}
void ViewReferee::ErasePendingLocked(EntryIterator found) {
  const auto& entry = found->second;
  pending_keys_.erase(entry.key);
  if (entry.key.kind == Kind::kInteraction) ordered_interactions_.erase(found->first);
  if (entry.action) interactions_.erase(entry.action->input.id);
  pending_.erase(found);
}
void ViewReferee::FinishLocked(EntryIterator found, Effects& effects) {
  auto& entry = found->second;
  if (entry.effect) {
    auto& lane = entry.native_cleanup ? effects.cleanup : effects.receipts;
    lane.push_back([effect = std::move(entry.effect), claim = std::move(*entry.claim)] { effect(claim); });
  }
  ErasePendingLocked(found);
}
void ViewReferee::MarkBatchClaimLocked(EntryIterator found, Claim claim, ReadyEntries& ready) {
  auto& entry = found->second;
  entry.claim.emplace(std::move(claim));
  if (entry.key.kind != Kind::kInteraction) ready.push_back(found);
}
void ViewReferee::DrainReadyLocked(const ReadyEntries& ready, Effects& effects) {
  // Merge the ticket-sorted batch with only the now-ready interaction prefix.
  // Arrivals behind a gap stay indexed, with their keys reserved until delivery.
  auto immediate = ready.begin();
  while (!ordered_interactions_.empty()) {
    const auto interaction = ordered_interactions_.begin()->second;
    while (immediate != ready.end() && (*immediate)->first < interaction->first)
      FinishLocked(*immediate++, effects);
    if (work_) ++work_->drain_visits;
    if (!interaction->second.claim) break;
    FinishLocked(interaction, effects);
  }
  while (immediate != ready.end()) FinishLocked(*immediate++, effects);
}
bool ViewReferee::ResolveLocked(Ticket ticket, Claim claim, Effects& effects) {
  auto found = pending_.find(ticket);
  if (found == pending_.end() || found->second.claim) return false;
  found->second.claim.emplace(std::move(claim));
  if (found->second.key.kind != Kind::kInteraction) {
    FinishLocked(found, effects);
  } else if (ordered_interactions_.begin()->first == ticket) {
    DrainReadyLocked({}, effects);
  }
  return true;
}
bool ViewReferee::Resolve(Ticket ticket, Outcome outcome) {
  return ResolveWithClaim(ticket, {outcome});
}
bool ViewReferee::ResolveWithClaim(Ticket ticket, Claim claim) {
  std::lock_guard delivery(delivery_);
  Effects effects;
  {
    std::lock_guard lock(mutex_);
    auto found = pending_.find(ticket);
    if (found == pending_.end() || found->second.claim ||
        (found->second.native_claimed && claim.outcome != Outcome::kDelivered)) return false;
    if (found->second.native_claimed) --native_claims_;
    ResolveLocked(ticket, std::move(claim), effects);
  }
  Deliver(std::move(effects));
  return true;
}
void ViewReferee::RetireTickets(const std::vector<Ticket>& tickets) {
  std::lock_guard delivery(delivery_);
  Effects effects;
  {
    std::lock_guard lock(mutex_);
    // Revoke the entire selection before letting the first ending reenter.
    ReadyEntries ready;
    for (auto ticket : tickets) {
      auto found = pending_.find(ticket);
      if (found != pending_.end() && !found->second.claim && !found->second.native_claimed)
        MarkBatchClaimLocked(found, {Outcome::kRetired}, ready);
    }
    std::ranges::sort(ready, {}, [](EntryIterator found) { return found->first; });
    DrainReadyLocked(ready, effects);
  }
  Deliver(std::move(effects));
}
void ViewReferee::RetireCaptureDocument(uint64_t document) {
  std::lock_guard delivery(delivery_);
  Effects effects;
  {
    std::lock_guard lock(mutex_);
    ReadyEntries ready;
    for (auto found = pending_.begin(); found != pending_.end(); ++found) {
      const auto& entry = found->second;
      if (entry.key.kind == Kind::kCapture &&
          entry.key.owner.document == document && !entry.claim &&
          !entry.native_claimed) {
        MarkBatchClaimLocked(found, {Outcome::kRetired}, ready);
      }
    }
    DrainReadyLocked(ready, effects);
  }
  Deliver(std::move(effects));
}
void ViewReferee::RetireNativeInteractions(Feature feature, std::function<void()> cleanup) {
  std::lock_guard delivery(delivery_);
  Effects effects;
  {
    std::lock_guard lock(mutex_);
    ReadyEntries ready;
    for (auto found = pending_.begin(); found != pending_.end(); ++found) {
      const auto& entry = found->second;
      if (entry.native_feature == feature && !entry.claim && !entry.native_claimed)
        MarkBatchClaimLocked(found, {Outcome::kRetired}, ready);
    }
    DrainReadyLocked(ready, effects);
  }
  Deliver(std::move(effects), std::move(cleanup));
}
bool ViewReferee::Pending(Ticket ticket) const {
  std::lock_guard lock(mutex_);
  const auto found = pending_.find(ticket);
  return found != pending_.end() && !found->second.claim && !found->second.native_claimed;
}
bool ViewReferee::ClaimNativeEffect(Ticket ticket, const DeliveryCheck& guard) {
  std::lock_guard delivery(delivery_);
  if (!Pending(ticket) || (guard && !guard())) return false;
  std::lock_guard lock(mutex_);
  auto found = pending_.find(ticket);
  if (found == pending_.end() || found->second.claim || found->second.native_claimed)
    return false;
  found->second.native_claimed = true;
  ++native_claims_;
  return true;
}
bool ViewReferee::Commit(Ticket ticket, const DeliveryCheck& guard,
                         std::function<void()> native_effect) {
  return CommitWithClaim(ticket, {Outcome::kDelivered}, guard, std::move(native_effect));
}
bool ViewReferee::CommitWithClaim(Ticket ticket, Claim claim, const DeliveryCheck& guard,
                                 std::function<void()> native_effect) {
  std::lock_guard delivery(delivery_);
  // Native callers run on CEF UI. Check immediately before claiming, with no
  // asynchronous gap; resolve before entering a potentially reentrant effect.
  const bool admitted = !guard || guard();
  Effects effects;
  {
    std::lock_guard lock(mutex_);
    auto found = pending_.find(ticket);
    if (found != pending_.end() && found->second.native_claimed) return false;
    if (!ResolveLocked(ticket, admitted ? std::move(claim) : Claim{Outcome::kRetired}, effects)) return false;
  }
  Deliver(std::move(effects), admitted ? std::move(native_effect) : std::function<void()>());
  return admitted;
}
bool ViewReferee::SurvivesAdvance(const Entry& entry, const Key& replacement) {
  if (entry.key.kind == Kind::kCapture) return true;
  return entry.key.owner == replacement.owner &&
      (!entry.key.epoch || entry.key.epoch == replacement.epoch ||
       (entry.allow_future_epoch && entry.key.epoch > replacement.epoch));
}
void ViewReferee::RetireLocked(std::optional<Key> replacement, bool drain_native,
                               Outcome outcome, Effects& effects) {
  if (cpu_ && (!replacement || cpu_->owner != replacement->owner ||
      cpu_->generation != replacement->epoch)) cpu_.reset();
  ReadyEntries ready;
  for (auto found = pending_.begin(); found != pending_.end(); ++found) {
    const auto& entry = found->second;
    if (entry.claim || entry.native_claimed || (drain_native && entry.key.kind == Kind::kInteraction)) continue;
    if (replacement && SurvivesAdvance(entry, *replacement)) continue;
    MarkBatchClaimLocked(found, {outcome}, ready);
  }
  DrainReadyLocked(ready, effects);
}
void ViewReferee::Advance(Owner owner, uint64_t epoch, bool drain_native) {
  std::lock_guard delivery(delivery_);
  Effects effects;
  {
    std::lock_guard lock(mutex_);
    RetireLocked(Key{owner, epoch}, drain_native, Outcome::kRetired, effects);
  }
  Deliver(std::move(effects));
}
void ViewReferee::BeginClose(bool drain_native) {
  std::lock_guard delivery(delivery_);
  Effects effects;
  {
    std::lock_guard lock(mutex_);
    closing_ = true;
    RevokeInputGateLocked();
    RetireLocked({}, drain_native, Outcome::kRetired, effects);
  }
  Deliver(std::move(effects));
}
void ViewReferee::EndDrain(bool peer_closed, std::function<void()> boundary) {
  Boundary([this, peer_closed, boundary = std::move(boundary)] {
    DrainTerminal(peer_closed);
    if (boundary) boundary();
  });
}
void ViewReferee::DrainTerminal(bool peer_closed) {
  Effects effects;
  {
    std::lock_guard lock(mutex_);
    closing_ = true;
    RevokeInputGateLocked();
    RetireLocked({}, false, peer_closed ? Outcome::kRetired : Outcome::kCancelled, effects);
  }
  Deliver(std::move(effects));
}
void ViewReferee::ArmCpu(Owner owner, uint64_t generation, uint64_t epoch) {
  std::lock_guard delivery(delivery_);
  Effects effects;
  {
    std::lock_guard lock(mutex_);
    if (!epoch || !generation || closing_ || owner.view != view_) return;
    if (cpu_ && cpu_->owner == owner && cpu_->generation == generation && cpu_->epoch == epoch) return;
    if (cpu_) ResolveLocked(cpu_->ticket, {Outcome::kRetired}, effects);
    const auto ticket = AdmitLocked({owner, generation, Kind::kCpuObservation, epoch}, {});
    if (ticket) cpu_ = CpuObservation{owner, generation, epoch, ticket, false, {}};
    else cpu_.reset();
  }
  Deliver(std::move(effects));
}
bool ViewReferee::CpuPicture(Owner owner, uint64_t generation, uint64_t epoch, uint64_t token) {
  std::lock_guard lock(mutex_);
  return cpu_ && !cpu_->observed && token && cpu_->owner == owner &&
      cpu_->generation == generation && cpu_->epoch == epoch && cpu_->pictures.insert(token).second;
}
void ViewReferee::ForgetCpu(Owner owner, uint64_t token) {
  std::lock_guard lock(mutex_);
  if (cpu_ && cpu_->owner == owner) cpu_->pictures.erase(token);
}
bool ViewReferee::ObserveCpu(Owner owner, uint64_t generation, uint64_t epoch, uint64_t token) {
  std::lock_guard delivery(delivery_);
  Effects effects;
  bool observed = false;
  {
    std::lock_guard lock(mutex_);
    if (!cpu_ || cpu_->observed || cpu_->owner != owner || cpu_->generation != generation ||
        cpu_->epoch != epoch || !cpu_->pictures.contains(token)) return false;
    observed = ResolveLocked(cpu_->ticket, {Outcome::kDelivered}, effects);
    cpu_->observed = observed;
    cpu_->pictures.clear();
  }
  Deliver(std::move(effects));
  return observed;
}
bool ViewReferee::HasCpu(Owner owner, uint64_t generation, uint64_t epoch) const {
  std::lock_guard lock(mutex_);
  return HasCpuLocked(owner, generation, epoch);
}
bool ViewReferee::HasCpuLocked(Owner owner, uint64_t generation, uint64_t epoch) const {
  return cpu_ && cpu_->observed && cpu_->owner == owner &&
      cpu_->generation == generation && cpu_->epoch == epoch;
}
bool ViewReferee::CpuBarrierSatisfied(Owner owner, uint64_t generation, uint64_t epoch,
                                     bool stream_active) const {
  std::lock_guard lock(mutex_);
  return closing_ || awaiting_popup_attachment_ || !stream_active ||
         HasCpuLocked(owner, generation, epoch);
}
std::optional<uint64_t> ViewReferee::NextInteraction() const {
  std::lock_guard lock(mutex_);
  if (closing_ || next_interaction_ == std::numeric_limits<uint64_t>::max()) return {};
  return next_interaction_;
}
bool ViewReferee::AdmitInteraction(Feature feature, Owner owner,
                                  stream::InteractionData input, ActionDelivery delivery) {
  std::lock_guard lock(mutex_);
  if (input.id != next_interaction_ || input.document != owner.document ||
      next_interaction_ == std::numeric_limits<uint64_t>::max()) return false;
  auto action = std::make_shared<Action>(Action{feature, owner, std::move(input)});
  auto ticket = AdmitLocked({owner, action->input.generation, Kind::kInteraction, action->input.id},
      [action, delivery = std::move(delivery)](const Claim& claim) mutable {
        if (claim.result) {
          action->input.dispatch_us = claim.result->dispatch_us;
          action->input.outcome = claim.result->outcome;
        } else {
          action->input.dispatch_us = 0;
          action->input.outcome = claim.outcome == Outcome::kRetired ? "retired" :
              claim.outcome == Outcome::kFailed ? "rejected:invalid" : "cancelled-unobserved";
        }
        delivery(std::move(*action));
      });
  if (!ticket) return false;
  pending_.at(ticket).action = action;
  interactions_.emplace(next_interaction_++, ticket);
  return true;
}
ViewReferee::Receipt ViewReferee::ResolveInteraction(
    Feature feature, Owner owner, const stream::InteractionData& value) {
  std::lock_guard delivery(delivery_);
  Effects effects;
  Receipt result;
  {
    std::lock_guard lock(mutex_);
    auto id = interactions_.find(value.id);
    if (id == interactions_.end()) return Receipt::kMissing;
    const auto ticket = id->second;
    auto& entry = pending_.at(ticket);
    if (entry.claim) return Receipt::kMissing;
    const auto& expected = *entry.action;
    if (value.outcome.empty() || expected.feature != feature || expected.owner != owner ||
        expected.input.document != value.document || expected.input.generation != value.generation ||
        expected.input.surface != value.surface || expected.input.capture_us != value.capture_us ||
        expected.input.source != value.source || expected.input.kind != value.kind ||
        expected.input.details != value.details) return Receipt::kInvalid;
    ResolveLocked(ticket, {Outcome::kDelivered, ActionResult{value.dispatch_us, value.outcome}}, effects);
    result = pending_.contains(ticket) ? Receipt::kPending : Receipt::kReady;
  }
  Deliver(std::move(effects));
  return result;
}
bool ViewReferee::CompleteInteraction(uint64_t id, ProviderResult result, uint64_t time,
                                      std::optional<Owner> current) {
  std::lock_guard delivery(delivery_);
  Effects effects;
  {
    std::lock_guard lock(mutex_);
    // A successful reply is not evidence of dispatch. During native close,
    // cancellation is likewise not a receipt: the drain resolves any gaps.
    if (result == ProviderResult::kOk || (result == ProviderResult::kCancelled && closing_))
      return false;
    auto found = interactions_.find(id);
    if (found == interactions_.end()) return false;
    const auto ticket = found->second;
    auto& entry = pending_.at(ticket);
    if (entry.claim) return false;
    // A live provider can refuse a request against a superseded document
    // without running the native action or emitting an interaction event.
    if (result == ProviderResult::kCancelled && current != entry.key.owner)
      result = ProviderResult::kRetired;
    const char* outcome = result == ProviderResult::kUnavailable ? "unavailable" :
        result == ProviderResult::kFailed ? "rejected:invalid" :
        result == ProviderResult::kRetired ? "retired" : "cancelled-unobserved";
    ResolveLocked(ticket, {Outcome::kDelivered,
        ActionResult{result == ProviderResult::kRetired ? 0 : time, outcome, result}}, effects);
  }
  Deliver(std::move(effects));
  return true;
}
ViewReferee::ClaimedEffect InteractionReceipt(
    std::function<void(Owner, std::string, std::string)> event, Owner owner,
    stream::InteractionData action, ProviderReply reply) {
  return [value = std::move(action), event = std::move(event), owner,
          reply = std::move(reply)](const ViewReferee::Claim& claim) mutable {
    value.dispatch_us = claim.result ? claim.result->dispatch_us : 0;
    value.outcome = claim.result ? claim.result->outcome : "retired";
    std::string receipt;
    if (stream::PackInteraction(value, &receipt))
      event(owner, stream::kInteractionOperation, std::move(receipt));
    reply(claim.result ? claim.result->provider : ProviderResult::kRetired, {});
  };
}
}  // namespace alloy::guest
