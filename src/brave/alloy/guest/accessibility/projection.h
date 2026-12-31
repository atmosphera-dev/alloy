// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_ACCESSIBILITY_PROJECTION_H_
#define BRAVE_ALLOY_GUEST_ACCESSIBILITY_PROJECTION_H_
#include <optional>
#include <string>
#include <vector>
#include "brave/alloy/guest/accessibility/model.h"
#include "brave/alloy/guest/protocol/session.h"
namespace alloy::guest::accessibility {
// What the guest answers to a resync while it is paused.
inline constexpr char kPausedReply[] = "paused";
// Serialized by the client adapter. Owns current validated state and at most
// one pending projection, not callback/toolkit objects or completed history.
class Projection {
 public:
  enum class Result { kQueued, kIgnored, kResync, kUnavailable };
  Result Receive(const base::DictValue& update) { return Adopt(update.Clone()); }
  Result Adopt(base::DictValue update);
  bool RequestResync();
  bool CompleteResync();
  // The guest is paused and has sent nothing. Its next snapshot starts over.
  void PostponeResync() { resync_pending_ = false; }
  bool SetOwner(Owner owner);
  // Whether |next| takes the place of |now|. Word of an owner can come late or twice.
  static bool Follows(const std::optional<Owner>& now, const Owner& next);
  const std::optional<Owner>& owner() const { return owner_; }
  void Fail();
  void Clear();
  bool ready() const { return model_.ready(); }
  bool pending() const { return pending_.has_value(); }
  bool unavailable() const { return unavailable_; }
  bool TakeUnavailable();
  std::optional<base::DictValue> Take();
 private:
  // The latest update without its trees; the model has them. An app that is slow
  // costs nothing for an update that it never gets.
  struct Pending { base::DictValue context; std::vector<std::string> trees; };
  Model model_;
  std::optional<Pending> pending_;
  uint64_t coalesced_ = 0;
  bool resync_pending_ = false, unavailable_ = false;
  std::optional<Owner> owner_;
};
}
#endif
