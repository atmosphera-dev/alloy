// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/accessibility/projection.h"
#include <utility>
#include "base/strings/string_number_conversions.h"
namespace alloy::guest::accessibility {
Projection::Result Projection::Adopt(base::DictValue update) {
  std::vector<std::string> trees;
  if (const auto* list = update.FindList("trees")) for (const auto& tree : *list)
    if (const auto* id = tree.is_dict() ? tree.GetDict().FindString("id") : nullptr) trees.push_back(*id);
  const bool snapshot = update.FindBool("snapshot").value_or(false);
  const auto result = model_.Adopt(
      update, partial_trees_ && !snapshot && !unseen_snapshot_ ? &unseen_ : nullptr);
  if (result == Model::Result::kOld) return Result::kIgnored;
  if (result == Model::Result::kResync) {
    Forget();
    if (resync_pending_ && snapshot) {
      resync_pending_ = false; Fail(); return Result::kUnavailable;
    }
    if (resync_pending_) return Result::kIgnored;
    resync_pending_ = true; return Result::kResync;
  }
  resync_pending_ = false;
  if (pending_) ++coalesced_; else coalesced_ = 0;
  if (snapshot) { unseen_snapshot_ = true; unseen_.Clear(); }
  update.Set("trees", base::ListValue());
  pending_.emplace(Pending{std::move(update), std::move(trees)});
  return Result::kQueued;
}
bool Projection::RequestResync() {
  Forget();
  if (resync_pending_) return false;
  resync_pending_ = true; return true;
}
bool Projection::CompleteResync() {
  resync_pending_ = false;
  if (model_.ready()) return true;
  Fail(); return false;
}
bool Projection::Follows(const std::optional<Owner>& now, const Owner& next) {
  return !now || !(next == *now || next.view != now->view || next.document < now->document ||
      (next.document == now->document && next.generation < now->generation));
}
bool Projection::SetOwner(Owner owner) {
  if (!Follows(owner_, owner)) return false;
  owner_ = owner; Clear(); return true;
}
void Projection::Forget() {
  model_.Clear(); pending_.reset(); coalesced_ = 0;
  unseen_snapshot_ = false; unseen_.Clear();
}
void Projection::Fail() { Forget(); resync_pending_ = false; unavailable_ = true; }
void Projection::Clear() { Forget(); resync_pending_ = unavailable_ = false; }
bool Projection::TakeUnavailable() { return std::exchange(unavailable_, false); }
std::optional<base::DictValue> Projection::Take() {
  const auto pending = std::exchange(pending_, std::nullopt);
  const auto coalesced = std::exchange(coalesced_, 0);
  if (!pending) return std::nullopt;
  auto update = partial_trees_ ? TakePartial(*pending) : TakeWhole(*pending, coalesced != 0);
  if (coalesced) update.Set("coalesced_updates", base::NumberToString(coalesced));
  return update;
}
base::DictValue Projection::TakeWhole(const Pending& pending, bool joined) const {
  return joined ? model_.Snapshot(pending.context) : model_.Delta(pending.context, pending.trees);
}
// Several updates become one difference. A snapshot instead would cost a slow app so much
// that it stays slow.
base::DictValue Projection::TakePartial(const Pending& pending) {
  const bool snapshot = std::exchange(unseen_snapshot_, false);
  const auto unseen = std::exchange(unseen_, {});
  return snapshot ? model_.Snapshot(pending.context) : model_.Difference(pending.context, unseen);
}
}
