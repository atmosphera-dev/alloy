// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_GUEST_CAPTURE_CONTROL_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_GUEST_CAPTURE_CONTROL_H_

#include <deque>
#include <functional>
#include <initializer_list>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "base/functional/callback.h"
#include "base/strings/string_number_conversions.h"
#include "brave/alloy/guest/protocol/session.h"
#include "brave/alloy/guest/session/extensions.h"

namespace alloy::capture {

// Every capture control message starts with the exact inner capture owner.
inline bool PackCaptureControl(guest::Owner owner,
                               std::initializer_list<std::string> rest,
                               std::string* payload) {
  std::vector<std::string> fields = {
      std::to_string(owner.view), std::to_string(owner.document),
      std::to_string(owner.request), std::to_string(owner.generation)};
  fields.insert(fields.end(), rest.begin(), rest.end());
  return guest::PackFields(fields, payload);
}

inline std::optional<guest::Owner> UnpackCaptureControl(
    const std::string& payload, size_t arguments,
    std::vector<std::string>* fields) {
  guest::Owner owner;
  if (!guest::UnpackFields(payload, 4 + arguments, fields) ||
      !base::StringToUint64((*fields)[0], &owner.view) || !owner.view ||
      !base::StringToUint64((*fields)[1], &owner.document) || !owner.document ||
      !base::StringToUint64((*fields)[2], &owner.request) || !owner.request ||
      !base::StringToUint64((*fields)[3], &owner.generation) || !owner.generation) {
    return std::nullopt;
  }
  return owner;
}

// The microphone and camera request phase (DeviceRequests), guest -> app:
// the request and its end; app -> guest: the app's consent.
inline constexpr char kDeviceRequest[] = "device-request";
inline constexpr char kDeviceRequestEnded[] = "device-request-ended";
inline constexpr char kDeviceConsent[] = "device-consent";
// App -> guest: the app's Unbind() of the view's capture binding (v3
// section 2, row 2). Every bound kind unbinds; each answers with its own
// "-unbound" event.
inline constexpr auto& kCaptureUnbind = guest::kCaptureUnbindOperation;
// App -> guest: the app's RevokeGrants(document, kinds) (v3 section 2,
// row 5); the payload is PackCaptureRevoke's.
inline constexpr auto& kCaptureRevoke = guest::kCaptureRevokeOperation;

// Endings name an inner capture owner the page may already have replaced;
// the app side delivers them even after the outer view owner changed.
bool IsCaptureEndEvent(std::string_view operation);

// The guest's answers to capture-unbind (Clarification 8): each comes after
// every kind the guest had bound sent its "-unbound" event, so once the app
// has the answer no event of that binding can follow, and the view's slot
// can take a new binding.
class CaptureUnbindAnswers {
 public:
  CaptureUnbindAnswers();
  ~CaptureUnbindAnswers();
  // An unbind awaiting |unbound| ("-unbound" operations). It's answered at
  // once when it awaits nothing and no earlier unbind is pending; answers
  // keep the unbinds' order.
  void Add(std::set<std::string, std::less<>> unbound, base::OnceClosure answer);
  // A "-unbound" event was sent: it counts for the earliest unbind awaiting
  // it. Other operations are ignored.
  void Unbound(std::string_view operation);
  // The view closes: every pending unbind is answered, in order.
  void Flush();

 private:
  struct Pending;
  void AnswerReady();
  std::deque<Pending> pending_;
};

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_GUEST_CAPTURE_CONTROL_H_
