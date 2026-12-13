// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_CONTROL_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_CONTROL_H_

#include "brave/alloy/guest/capture/guest_capture_control.h"

namespace alloy::capture {

inline constexpr char kMicrophoneCatalog[] = "microphone-catalog";
inline constexpr char kMicrophoneConsent[] = "microphone-consent";
inline constexpr char kMicrophoneStart[] = "microphone-start";
inline constexpr char kMicrophonePacket[] = "microphone-packet";
inline constexpr char kMicrophoneStop[] = "microphone-stop";
inline constexpr char kMicrophoneUnbind[] = "microphone-unbind";

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_CONTROL_H_
