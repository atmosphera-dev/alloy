// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_CONTROL_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_CONTROL_H_

#include <optional>
#include <string>

#include "brave/alloy/guest/capture/guest_capture_control.h"
#include "brave/alloy/guest/capture/microphone_broker.h"

namespace alloy::capture {

// App -> guest calls. Consent and fail reuse the camera's kind-neutral
// payloads (owner plus device or failure). The app's Started answer travels
// with its sealed PCM ring (guest::kMicrophoneRingOperation, the display
// audio ring payload); packets name one ring credit each.
inline constexpr char kMicrophoneCatalog[] = "microphone-catalog";
inline constexpr char kMicrophoneConsent[] = "microphone-consent";
inline constexpr char kMicrophoneFail[] = "microphone-fail";
inline constexpr char kMicrophonePacket[] = "microphone-packet";
// The app ends the stream (REVOKED), or reports a late device failure.
inline constexpr char kMicrophoneStop[] = "microphone-stop";
inline constexpr char kMicrophoneDeviceError[] = "microphone-device-error";
// The app's mute of a started stream; the camera's mute payload.
inline constexpr char kMicrophoneMute[] = "microphone-mute";
inline constexpr char kMicrophoneUnbind[] = "microphone-unbind";
// Guest -> app events. Request and stream endings reuse the camera payloads.
inline constexpr char kMicrophoneRequest[] = "microphone-request";
inline constexpr char kMicrophoneRequestEnded[] = "microphone-request-ended";
inline constexpr char kMicrophoneStart[] = "microphone-start";
inline constexpr char kMicrophoneEnd[] = "microphone-end";
inline constexpr char kMicrophoneUnbound[] = "microphone-unbound";

bool PackMicrophoneRequest(const MicrophoneRequestInfo& info,
                           std::string* payload);
std::optional<MicrophoneRequestInfo> UnpackMicrophoneRequest(
    const std::string& payload);

bool PackMicrophoneStart(const MicrophoneStreamInfo& info, std::string* payload);
std::optional<MicrophoneStreamInfo> UnpackMicrophoneStart(
    const std::string& payload);

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_CONTROL_H_
