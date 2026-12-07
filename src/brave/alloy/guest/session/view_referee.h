// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_SESSION_VIEW_REFEREE_H_
#define BRAVE_ALLOY_GUEST_SESSION_VIEW_REFEREE_H_

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <utility>
#include <vector>
#include "brave/alloy/guest/providers.h"
#include "brave/alloy/guest/stream/interaction.h"

namespace alloy::guest {
// One per native view, shared by its adapters. The referee owns endings, not
// transport or resource storage. Effects enqueue on the adapter's existing
// delivery lane and always run after the referee has erased their authority.
class ViewReferee {
 public:
  enum class Kind { kInteraction, kHeldTouch, kMouseCapture, kPublication,
                    kFrame, kLease, kTiming, kCpuObservation };
  enum class Outcome { kDelivered, kCancelled, kRetired, kFailed };
  struct Key {
    Owner owner;
    uint64_t epoch = 0;
    Kind kind = Kind::kInteraction;
    uint64_t id = 0;
    bool operator==(const Key&) const = default;
  };
  using Ticket = uint64_t;
  using Effect = std::function<void(Outcome)>;
  struct Action { Feature feature; Owner owner; stream::InteractionData input; };
  using ActionDelivery = std::function<void(Action)>;
  enum class Receipt { kMissing, kInvalid, kPending, kReady };

  explicit ViewReferee(uint64_t view) : view_(view) {}
  Ticket Admit(Key key, Effect effect);
  std::pair<Ticket, Ticket> AdmitPair(Key first, Effect first_effect,
                                     Key second, Effect second_effect);
  bool Resolve(Ticket ticket, Outcome outcome);
  bool Pending(Ticket ticket) const;
  bool Commit(Ticket ticket, const DeliveryCheck& guard,
               std::function<void()> native_effect);
  void Boundary(std::function<void()> effect);
  void Advance(Owner owner, uint64_t epoch, bool drain_native = false);
  void BeginClose(bool drain_native = false);
  void EndDrain(bool peer_closed);
  void ArmCpu(Owner owner, uint64_t generation, uint64_t epoch);
  bool CpuPicture(Owner owner, uint64_t generation, uint64_t epoch, uint64_t token);
  void ForgetCpu(Owner owner, uint64_t token);
  bool ObserveCpu(Owner owner, uint64_t generation, uint64_t epoch, uint64_t token);
  bool HasCpu(Owner owner, uint64_t generation, uint64_t epoch) const;

  std::optional<uint64_t> NextInteraction() const;
  bool AdmitInteraction(Feature feature, Owner owner,
                        stream::InteractionData input, ActionDelivery delivery);
  Receipt ResolveInteraction(Feature feature, Owner owner,
                             const stream::InteractionData& receipt);
  bool CompleteInteraction(uint64_t id, ProviderResult result, uint64_t time,
                           std::optional<Owner> current);

 private:
  struct Entry {
    Key key;
    Effect effect;
    std::optional<Outcome> outcome;
    std::shared_ptr<Action> action;
  };
  using Effects = std::vector<std::function<void()>>;
  Ticket AdmitLocked(Key key, Effect effect);
  bool ResolveLocked(Ticket ticket, Outcome outcome, Effects& effects);
  void DrainLocked(Effects& effects);
  void RetireLocked(std::optional<Key> replacement, bool drain_native,
                    Outcome outcome, Effects& effects);
  void Deliver(Effects effects, std::function<void()> native_effect = {});

  const uint64_t view_;
  // Serialize claiming an ending and enqueueing its effects across adapters.
  // Native effects may synchronously reenter the same view on CEF UI.
  std::recursive_mutex delivery_;
  unsigned delivery_depth_ = 0;
  std::vector<std::function<void()>> boundaries_;
  mutable std::mutex mutex_;
  bool closing_ = false;
  Ticket next_ticket_ = 1;
  uint64_t next_interaction_ = 1;
  std::map<Ticket, Entry> pending_;
  std::map<uint64_t, Ticket> interactions_;
  struct CpuObservation {
    Owner owner;
    uint64_t generation, epoch;
    Ticket ticket;
    bool observed = false;
    std::set<uint64_t> pictures;
  };
  std::optional<CpuObservation> cpu_;
};
}  // namespace alloy::guest
#endif
