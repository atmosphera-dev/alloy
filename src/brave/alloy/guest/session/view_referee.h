// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_SESSION_VIEW_REFEREE_H_
#define BRAVE_ALLOY_GUEST_SESSION_VIEW_REFEREE_H_

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <utility>
#include <vector>
#include "base/files/scoped_file.h"
#include "brave/alloy/guest/providers.h"
#include "brave/alloy/guest/stream/interaction.h"

namespace alloy::guest {
// One per view, shared by its adapters. The referee owns admission and endings,
// not transport or picture storage. Effects enqueue on the adapter's existing
// delivery lane and always run after the referee has erased their authority.
class ViewReferee {
 public:
  enum class Kind { kInteraction, kHeldTouch, kMouseCapture, kPublication,
                    kFrame, kLease, kTiming, kCpuObservation, kHeldKey,
                    kCapture };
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
  struct ActionResult {
    uint64_t dispatch_us;
    std::string outcome;
    ProviderResult provider = ProviderResult::kOk;
  };
  struct Claim {
    Outcome outcome;
    std::optional<ActionResult> result = {};
  };
  using ClaimedEffect = std::function<void(const Claim&)>;
  struct Action { Feature feature; Owner owner; stream::InteractionData input; };
  using ActionDelivery = std::function<void(Action)>;
  enum class Receipt { kMissing, kInvalid, kPending, kReady };

  struct WorkForTesting {
    size_t admission_comparisons = 0;
    size_t drain_visits = 0;
  };
  struct CaptureTerminal {
    Owner owner;
    uint32_t app_packets;
    uint32_t app_gaps;
    uint64_t ingress_dropped_packets;
    bool downstream_results_final;
    bool accounting_incomplete;
    bool accounting_invalid;
  };
  using CaptureTerminalSink = std::function<void(const CaptureTerminal&)>;
  // The optional work counters must outlive the referee. Read them only when
  // no referee work is concurrent.
  explicit ViewReferee(uint64_t view, bool pending_popup = false,
                       WorkForTesting* work = nullptr,
                       CaptureTerminalSink capture_terminal = {})
      : view_(view), work_(work), capture_terminal_(std::move(capture_terminal)),
        awaiting_popup_attachment_(pending_popup),
        pending_keys_(KeyLess{work}) {}
  using MakePipe = std::function<int(int*, int)>;
  bool OpenInputGate();
  bool OpenInputGate(const MakePipe& make_pipe);
  std::shared_ptr<const base::ScopedFD> InputGuard() const;
  // Synchronous and callback-free so admission can be stopped under the
  // client session lock, before receipt draining reaches this view.
  void RevokeInputGate();
  bool AwaitingPopupAttachment() const;
  bool AttachPopup();
  Ticket Admit(Key key, Effect effect);
  Ticket AdmitWithClaim(Key key, ClaimedEffect effect);
  // Capture owners use the requesting document, request, and capture
  // generation, independently of the picture producer's owner/epoch.
  Ticket AdmitCapture(Owner owner, Effect effect);
  void RetireCaptureDocument(uint64_t document);
  // Called by the exact capture's synchronous retirement effect; no IPC and
  // no record is kept after the native observer returns.
  void ReceiveCaptureTerminal(const CaptureTerminal& record) const;
  // Only a ticket owned by this view may defer provider cancellation to the
  // ordered native receipt. Operation names alone do not imply admission.
  Ticket AdmitNativeInteraction(Feature feature, Key key, ClaimedEffect effect,
                                const ProviderReply& reply);
  // Revoke this feature's unclaimed native work as a batch before cleanup or
  // receipts can reenter. Other features and native winners keep their tickets.
  void RetireNativeInteractions(Feature feature, std::function<void()> cleanup);
  // Native target cleanup is synchronous, even inside a receipt or native call.
  Ticket AdmitNativeCleanup(Key key, Effect cleanup);
  std::pair<Ticket, Ticket> AdmitPair(Key first, Effect first_effect,
                                     Key second, Effect second_effect);
  // The resource lane can precede the matching control-lane configuration.
  std::pair<Ticket, Ticket> AdmitFrameJoin(Owner owner, uint64_t epoch,
      uint64_t token, Effect lease_effect, Effect frame_effect);
  bool Resolve(Ticket ticket, Outcome outcome);
  bool ResolveWithClaim(Ticket ticket, Claim claim);
  void RetireTickets(const std::vector<Ticket>& tickets);
  bool Pending(Ticket ticket) const;
  // For effects whose final admission and completion are separate callbacks
  // on native UI. Claim immediately before the effect, then resolve on the
  // same UI turn. Reentrant retirement cannot replace the claimed result.
  bool ClaimNativeEffect(Ticket ticket, const DeliveryCheck& guard);
  bool Commit(Ticket ticket, const DeliveryCheck& guard,
               std::function<void()> native_effect);
  bool CommitWithClaim(Ticket ticket, Claim claim, const DeliveryCheck& guard,
                       std::function<void()> native_effect);
  void Boundary(std::function<void()> effect);
  void Advance(Owner owner, uint64_t epoch, bool drain_native = false);
  void BeginClose(bool drain_native = false);
  void EndDrain(bool peer_closed, std::function<void()> boundary = {});
  void ArmCpu(Owner owner, uint64_t generation, uint64_t epoch);
  bool CpuPicture(Owner owner, uint64_t generation, uint64_t epoch, uint64_t token);
  void ForgetCpu(Owner owner, uint64_t token);
  bool ObserveCpu(Owner owner, uint64_t generation, uint64_t epoch, uint64_t token);
  bool HasCpu(Owner owner, uint64_t generation, uint64_t epoch) const;
  bool CpuBarrierSatisfied(Owner owner, uint64_t generation, uint64_t epoch,
                           bool stream_active) const;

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
    ClaimedEffect effect;
    std::optional<Claim> claim;
    std::shared_ptr<Action> action;
    bool native_claimed = false;
    bool native_cleanup = false;
    std::optional<Feature> native_feature = {};
    bool allow_future_epoch = false;
  };
  struct Effects {
    std::vector<std::function<void()>> receipts;
    std::vector<std::function<void()>> cleanup;
  };
  struct KeyLess {
    WorkForTesting* work;
    bool operator()(const Key& left, const Key& right) const;
  };
  using PendingEntries = std::map<Ticket, Entry>;
  using EntryIterator = PendingEntries::iterator;
  using ReadyEntries = std::vector<EntryIterator>;

  static ClaimedEffect WithoutResult(Effect effect);
  Ticket AdmitLocked(Key key, ClaimedEffect effect, bool native_cleanup = false);
  std::pair<Ticket, Ticket> AdmitPairLocked(Key first, Effect first_effect,
                                           Key second, Effect second_effect);
  static bool SurvivesAdvance(const Entry& entry, const Key& replacement);
  bool ResolveLocked(Ticket ticket, Claim claim, Effects& effects);
  void ErasePendingLocked(EntryIterator found);
  void FinishLocked(EntryIterator found, Effects& effects);
  void MarkBatchClaimLocked(EntryIterator found, Claim claim, ReadyEntries& ready);
  void DrainReadyLocked(const ReadyEntries& ready, Effects& effects);
  void RetireLocked(std::optional<Key> replacement, bool drain_native,
                    Outcome outcome, Effects& effects);
  void Deliver(Effects effects, std::function<void()> native_effect = {});
  void DrainReceipts();
  void DrainBoundaries();
  void DrainTerminal(bool peer_closed);
  void RevokeInputGateLocked();
  bool HasCpuLocked(Owner owner, uint64_t generation, uint64_t epoch) const;

  const uint64_t view_;
  WorkForTesting* const work_;
  const CaptureTerminalSink capture_terminal_;
  // Serialize claiming an ending and enqueueing its effects across adapters.
  // Native effects may synchronously reenter the same view on CEF UI.
  std::recursive_mutex delivery_;
  bool delivering_ = false;
  bool delivering_boundaries_ = false;
  size_t native_claims_ = 0;
  std::deque<std::function<void()>> receipts_;
  std::deque<std::function<void()>> boundaries_;
  mutable std::mutex mutex_;
  bool closing_ = false;
  struct InputGate {
    std::shared_ptr<const base::ScopedFD> read;
    base::ScopedFD write;
  };
  std::optional<InputGate> input_gate_;
  bool input_gate_revoked_ = false;
  bool awaiting_popup_attachment_;
  Ticket next_ticket_ = 1;
  uint64_t next_interaction_ = 1;
  PendingEntries pending_;
  std::set<Key, KeyLess> pending_keys_;
  // Includes native and portable interactions, in shared ticket order.
  // The action-ID index below only covers portable interactions.
  std::map<Ticket, EntryIterator> ordered_interactions_;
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
// Reports an action's end once, on the feature's own event, then answers the call.
ViewReferee::ClaimedEffect InteractionReceipt(
    std::function<void(Owner, std::string, std::string)> event, Owner owner,
    stream::InteractionData action, ProviderReply reply);
}  // namespace alloy::guest
#endif
