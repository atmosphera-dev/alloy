// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/session/session.h"

#include <limits>
#include <vector>

#include "base/functional/callback.h"
#include "base/strings/string_number_conversions.h"
#include "cef/include/internal/alloy_guest_navigation_types.h"

namespace alloy::guest {
namespace {
bool Next(uint64_t value) {
  return value != 0 && value != std::numeric_limits<uint64_t>::max();
}

bool ParseFlag(const std::string& field, bool* value) {
  if (field != "0" && field != "1") return false;
  *value = field == "1";
  return true;
}
}  // namespace

std::string_view NavigationControlName(NavigationControl control) {
  switch (control) {
    case NavigationControl::kBack: return "back";
    case NavigationControl::kForward: return "forward";
    case NavigationControl::kReload: return "reload";
    case NavigationControl::kReloadIgnoreCache: return "reload-ignore-cache";
    case NavigationControl::kStop: return "stop";
  }
  return {};
}

bool PackNavigationControl(NavigationControl control, std::string* payload) {
  return PackFields({std::string(NavigationControlName(control))}, payload);
}

bool UnpackNavigationControl(const std::string& payload, NavigationControl* control) {
  std::vector<std::string> fields;
  if (!UnpackFields(payload, 1, &fields)) return false;
  for (auto value : {NavigationControl::kBack, NavigationControl::kForward,
                     NavigationControl::kReload, NavigationControl::kReloadIgnoreCache,
                     NavigationControl::kStop}) {
    if (fields[0] == NavigationControlName(value)) {
      *control = value;
      return true;
    }
  }
  return false;
}

bool ValidNavigationControl(NavigationControl control, uint64_t request) {
  return control == NavigationControl::kStop ? !request : IsAppNavigation(request);
}

NavigationStart ClassifyNavigationStart(bool main_frame_tagged, bool any_started) {
  if (main_frame_tagged) return NavigationStart::kMainFrame;
  return any_started ? NavigationStart::kSubframesOnly : NavigationStart::kNothing;
}

bool LoadStillWanted(const base::OnceCallback<void(int)>& completion) {
  return !completion.is_null();
}

int NavigationEndStatus(bool committed, bool renderer_gone, int net_error) {
  return !committed && renderer_gone ? ALLOY_GUEST_NAVIGATION_RENDERER_CRASHED : net_error;
}

bool TitleDiffers(const std::optional<SentTitle>& sent, uint64_t document,
                  const std::string& title) {
  return !sent || sent->document != document || sent->title != title;
}

bool PackNavigationState(const NavigationState& state, std::string* payload) {
  return PackFields({state.url, state.can_go_back ? "1" : "0",
                     state.can_go_forward ? "1" : "0", state.is_loading ? "1" : "0"},
                    payload);
}

bool UnpackNavigationState(const std::string& payload, NavigationState* state) {
  std::vector<std::string> fields;
  NavigationState value;
  if (!UnpackFields(payload, 4, &fields) || !ParseFlag(fields[1], &value.can_go_back) ||
      !ParseFlag(fields[2], &value.can_go_forward) || !ParseFlag(fields[3], &value.is_loading))
    return false;
  value.url = std::move(fields[0]);
  *state = std::move(value);
  return true;
}

std::string PackLostDocument(uint64_t document) {
  return std::to_string(document);
}

std::optional<uint64_t> UnpackLostDocument(const std::string& payload) {
  uint64_t document = 0;
  return base::StringToUint64(payload, &document) &&
                 PackLostDocument(document) == payload
             ? std::optional(document)
             : std::nullopt;
}

bool Session::Prepared(const ProtectionReport& report) {
  if (state_ != State::kStarting || !report.bootstrap_before_engine ||
      !report.inherited_handles_closed || !report.runtime_supervision)
    return false;
  report_ = report;
  state_ = State::kPrepared;
  return true;
}

bool Session::Accept(Protection required, bool allow_developmental_unavailable) {
  if (state_ != State::kPrepared || accepted_ || required < Protection::kUnavailable ||
      required > Protection::kReadOnlyView ||
      (report_.filesystem == Protection::kUnavailable &&
       !allow_developmental_unavailable) || report_.filesystem < required)
    return false;
  accepted_ = true;
  return true;
}

bool Session::Activate() {
  if (state_ != State::kPrepared || !accepted_)
    return false;
  state_ = State::kActive;
  return true;
}

void Session::RetireAll() {
  owners_.clear();
  accepted_ = false;
}

bool Session::BeginClose() {
  if (state_ == State::kClosing || state_ == State::kClosed ||
      state_ == State::kFailed)
    return false;
  state_ = State::kClosing;
  RetireAll();
  return true;
}

bool Session::CanDispatchControl(Message message) const {
  if (state_ != State::kClosing) return true;
#if BUILDFLAG(ALLOY_ENABLE_DIAGNOSTIC_LOGGING)
  if (message == Message::kMediaDiagnostic) return true;
#endif
  return message == Message::kExtensionEvent || message == Message::kViewClosed ||
         message == Message::kClosed || message == Message::kFailure;
}

void Session::Closed() {
  RetireAll();
  state_ = State::kClosed;
}

void Session::Fail() {
  RetireAll();
  state_ = State::kFailed;
}

std::optional<Owner> Session::CreateView(uint64_t request) {
  if (state_ != State::kActive || !Next(next_view_) || next_view_ >= (uint64_t{1} << 63) || !Next(next_request_))
    return std::nullopt;
  Owner owner{next_view_++, 0, request ? request : next_request_++, 1};
  owners_.emplace(owner.view, owner);
  return owner;
}
std::optional<Owner> Session::CreateNativeView() {
  if (state_ != State::kActive || !Next(next_native_view_) || !Next(next_request_)) return std::nullopt;
  Owner owner{next_native_view_++, 0, next_request_++, 1};
  owners_.emplace(owner.view, owner);
  return owner;
}
bool Session::ObserveNativeView(const Owner& owner) {
  if (state_ != State::kActive || owner.view < (uint64_t{1} << 63) || !Next(owner.view) ||
      owner.document || owner.generation != 1 || owner.request < (uint64_t{1} << 63) ||
      !Next(owner.request) || owners_.contains(owner.view)) return false;
  owners_.emplace(owner.view, owner);
  return true;
}

std::optional<Owner> Session::Navigate(uint64_t view, uint64_t request) {
  auto found = owners_.find(view);
  if (state_ != State::kActive || found == owners_.end() ||
      !Next(next_document_) || !Next(next_request_) ||
      !Next(found->second.generation))
    return std::nullopt;
  found->second.document = next_document_++;
  found->second.request = request ? request : next_request_++;
  ++found->second.generation;
  return found->second;
}

std::optional<Owner> Session::Find(uint64_t view) const {
  auto found = owners_.find(view);
  if (state_ != State::kActive || found == owners_.end())
    return std::nullopt;
  return found->second;
}

bool Session::Observe(const Owner& owner) {
  auto found = owners_.find(owner.view);
  if (state_ != State::kActive || found == owners_.end() || !owner.document ||
      !owner.request || owner.document <= found->second.document ||
      owner.generation <= found->second.generation)
    return false;
  found->second = owner;
  return true;
}

bool Session::ObserveGeneration(const Owner& owner) {
  auto found = owners_.find(owner.view);
  if (state_ != State::kActive || found == owners_.end() ||
      owner.document != found->second.document || owner.request != found->second.request ||
      owner.generation <= found->second.generation)
    return false;
  found->second = owner;
  return true;
}

bool Session::RetireView(uint64_t view) {
  return state_ == State::kActive && owners_.erase(view) != 0;
}

bool Session::Owns(const Owner& owner) const {
  auto found = owners_.find(owner.view);
  return state_ == State::kActive && found != owners_.end() &&
         found->second == owner;
}

std::optional<Owner> Session::RestartStream(uint64_t view) {
  auto found = owners_.find(view);
  if (state_ != State::kActive || found == owners_.end() ||
      !Next(found->second.generation))
    return std::nullopt;
  ++found->second.generation;
  return found->second;
}

bool Session::CanNavigate(const Owner& origin) const {
  auto current = Find(origin.view);
  return current && current->document == origin.document;
}
}  // namespace alloy::guest
