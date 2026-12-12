// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_CONTROL_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_CONTROL_H_

#include <initializer_list>
#include <optional>
#include <string>
#include <vector>

#include "base/strings/string_number_conversions.h"
#include "brave/alloy/guest/protocol/session.h"

namespace alloy::capture {

inline constexpr char kMicrophoneCatalog[] = "microphone-catalog";
inline constexpr char kMicrophoneConsent[] = "microphone-consent";
inline constexpr char kMicrophoneStart[] = "microphone-start";
inline constexpr char kMicrophonePacket[] = "microphone-packet";
inline constexpr char kMicrophoneStop[] = "microphone-stop";
inline constexpr char kMicrophoneUnbind[] = "microphone-unbind";

inline bool PackMicrophoneControl(guest::Owner owner,
                                 std::initializer_list<std::string> rest,
                                 std::string* payload) {
  std::vector<std::string> fields = {
      std::to_string(owner.view), std::to_string(owner.document),
      std::to_string(owner.request), std::to_string(owner.generation)};
  fields.insert(fields.end(), rest.begin(), rest.end());
  return guest::PackFields(fields, payload);
}

inline std::optional<guest::Owner> UnpackMicrophoneControl(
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

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_CONTROL_H_
