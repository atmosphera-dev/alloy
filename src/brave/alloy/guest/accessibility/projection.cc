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
  const auto result = model_.Adopt(update);
  if (result == Model::Result::kOld) return Result::kIgnored;
  if (result == Model::Result::kResync) {
    pending_.reset(); coalesced_ = 0;
    if (resync_pending_ && update.FindBool("snapshot").value_or(false)) {
      resync_pending_ = false; Fail(); return Result::kUnavailable;
    }
    if (resync_pending_) return Result::kIgnored;
    resync_pending_ = true; return Result::kResync;
  }
  resync_pending_ = false;
  if (pending_) ++coalesced_; else coalesced_ = 0;
  update.Set("trees", base::ListValue());
  pending_.emplace(Pending{std::move(update), std::move(trees)});
  return Result::kQueued;
}
bool Projection::RequestResync() {
  model_.Clear(); pending_.reset(); coalesced_ = 0;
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
void Projection::Fail() { model_.Clear(); pending_.reset(); coalesced_ = 0; resync_pending_ = false; unavailable_ = true; }
void Projection::Clear() { model_.Clear(); pending_.reset(); coalesced_ = 0; resync_pending_ = unavailable_ = false; }
bool Projection::TakeUnavailable() { return std::exchange(unavailable_, false); }
std::optional<base::DictValue> Projection::Take() {
  const auto pending = std::exchange(pending_, std::nullopt);
  const auto coalesced = std::exchange(coalesced_, 0);
  if (!pending) return std::nullopt;
  if (!coalesced) return model_.Delta(pending->context, pending->trees);
  auto snapshot = model_.Snapshot(pending->context);
  snapshot.Set("coalesced_updates", base::NumberToString(coalesced));
  return snapshot;
}
}
