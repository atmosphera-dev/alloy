// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_SESSION_SESSION_H_
#define BRAVE_ALLOY_GUEST_SESSION_SESSION_H_

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "base/functional/callback_forward.h"
#include "brave/alloy/guest/protocol/session.h"

namespace alloy::guest {

// A wire owner carries either an SDK Navigate ID or an internal native ID.
inline constexpr uint64_t kNativeRequestBit = uint64_t{1} << 63;
inline bool IsAppNavigation(uint64_t request) {
  return request && request < kNativeRequestBit;
}

// Navigation belongs to its original view/document/request. A GPU stream epoch
// is independent: recovery must not silently retire a still-live navigation.
inline bool SameNavigation(const Owner& original, const Owner& current) {
  return original.view == current.view && original.document == current.document &&
         original.request == current.request;
}

// One completion owner per native navigation, independent of stream epochs.
// Crash, native load/error and replacement compete for this same single use.
class NavigationOutcome {
 public:
  std::optional<Owner> Begin(Owner owner) {
    return std::exchange(pending_, owner);
  }
  bool Owns(const Owner& current) const {
    return pending_ && SameNavigation(*pending_, current);
  }
  std::optional<Owner> Finish(const Owner& current) {
    if (!Owns(current)) return std::nullopt;
    auto original = std::exchange(pending_, std::nullopt);
    original->generation = current.generation;
    return original;
  }
  void Retire() { pending_.reset(); }
 private:
  std::optional<Owner> pending_;
};

// History, reload and stop commands. Unlike a URL, they apply to whatever the
// view shows when they arrive.
enum class NavigationControl { kBack, kForward, kReload, kReloadIgnoreCache, kStop };
std::string_view NavigationControlName(NavigationControl control);
bool PackNavigationControl(NavigationControl control, std::string* payload);
bool UnpackNavigationControl(const std::string& payload, NavigationControl* control);
// Every control except stop is a request with one completion.
bool ValidNavigationControl(NavigationControl control, uint64_t request);

// What a history or reload call started, and so who completes its request.
enum class NavigationStart {
  kMainFrame,      // The tagged native request completes it.
  kSubframesOnly,  // The current document stays; complete now.
  kNothing,        // Aborted without a document.
};
NavigationStart ClassifyNavigationStart(bool main_frame_tagged, bool any_started);

// Whether a deferred load should still start. |completion| is null once the
// request was reported or a native navigation took it over.
bool LoadStillWanted(const base::OnceCallback<void(int)>& completion);

// The status of a navigation that did not load. A request that ended because its
// own renderer died is a crash, not a cancellation.
int NavigationEndStatus(bool committed, bool renderer_gone, int net_error);

// The last title sent to the app, and the document it was for.
struct SentTitle {
  uint64_t document = 0;
  std::string title;
};
bool TitleDiffers(const std::optional<SentTitle>& sent, uint64_t document,
                  const std::string& title);

struct NavigationState {
  std::string url;
  bool can_go_back = false;
  bool can_go_forward = false;
  bool is_loading = false;
  bool operator==(const NavigationState&) const = default;
};
bool PackNavigationState(const NavigationState& state, std::string* payload);
bool UnpackNavigationState(const std::string& payload, NavigationState* state);

// The document that was lost with its renderer, zero if there was none.
std::string PackLostDocument(uint64_t document);
std::optional<uint64_t> UnpackLostDocument(const std::string& payload);

enum class State { kStarting, kPrepared, kActive, kClosing, kClosed, kFailed };
enum class Protection { kUnavailable, kNamedWritersOnly, kDataWritesDenied,
                        kReadOnlyView };

// Copied actual startup facts, not an environment-marker assertion. M2 supplies
// the enforcement provider; the foundation can only report unavailable.
struct ProtectionReport {
  Protection filesystem = Protection::kUnavailable;
  bool bootstrap_before_engine = false;
  bool inherited_handles_closed = false;
  bool runtime_supervision = false;
  bool ram_scratch = false;
  std::string sandbox;
  std::string limits;
};

// The one session/control owner. Call on its serialized client/host sequence.
// IDs never migrate to a replacement document, view or stream generation.
class Session {
 public:
  State state() const { return state_; }
  bool Prepared(const ProtectionReport& report);
  bool Accept(Protection required, bool allow_developmental_unavailable);
  bool Activate();
  bool BeginClose();
  // The SDK still receives ordered terminal control after revoking admission.
  bool CanDispatchControl(Message message) const;
  void Closed();
  void Fail();
  std::optional<Owner> CreateView(uint64_t request = 0);
  // Host-originated views have their own ID namespace; ordinary app creates
  // cannot race or reuse an offered popup's session identity.
  std::optional<Owner> CreateNativeView();
  bool ObserveNativeView(const Owner& owner);
  // Only the browser/native navigation owner issues document identities. The
  // client observes those identities; enqueueing a URL is not a document commit.
  std::optional<Owner> Navigate(uint64_t view, uint64_t request = 0);
  std::optional<Owner> Find(uint64_t view) const;
  bool Observe(const Owner& owner);
  bool ObserveGeneration(const Owner& owner);
  bool RetireView(uint64_t view);
  bool Owns(const Owner& owner) const;
  // A command to go somewhere belongs to the view, not to the document that the
  // app knew when it gave it. The guest can be ahead of the app: an earlier
  // command or the page itself may have started a document meanwhile.
  bool CanNavigate(const Owner& origin) const;
  std::optional<Owner> RestartStream(uint64_t view);

 private:
  void RetireAll();
  State state_ = State::kStarting;
  ProtectionReport report_;
  bool accepted_ = false;
  uint64_t next_view_ = 1;
  uint64_t next_native_view_ = uint64_t{1} << 63;
  uint64_t next_document_ = 1;
  uint64_t next_request_ = kNativeRequestBit;
  std::map<uint64_t, Owner> owners_;
};
}  // namespace alloy::guest
#endif  // BRAVE_ALLOY_GUEST_SESSION_SESSION_H_
