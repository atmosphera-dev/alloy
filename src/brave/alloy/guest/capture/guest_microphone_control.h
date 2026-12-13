// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_CONTROL_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_CONTROL_H_

#include <optional>
#include <string>
#include <vector>

#include "brave/alloy/guest/capture/guest_capture_control.h"
#include "brave/alloy/guest/capture/microphone_broker.h"

namespace alloy::capture {

// App -> guest calls. Requests and consent are the device request phase's
// (kDeviceRequest, kDeviceConsent); fail reuses the camera's payload. The
// app's Started answer travels with its sealed PCM ring
// (guest::kMicrophoneRingOperation, the display audio ring payload); packets
// name one ring credit each.
inline constexpr auto& kMicrophoneCatalog = guest::kMicrophoneCatalogOperation;
inline constexpr char kMicrophoneFail[] = "microphone-fail";
inline constexpr char kMicrophonePacket[] = "microphone-packet";
// The app ends the stream (REVOKED), or reports a late device failure.
inline constexpr char kMicrophoneStop[] = "microphone-stop";
inline constexpr char kMicrophoneDeviceError[] = "microphone-device-error";
// The app's mute of a started stream; the camera's mute payload.
inline constexpr char kMicrophoneMute[] = "microphone-mute";
// Guest -> app events. Stream endings reuse the camera payloads.
inline constexpr char kMicrophoneStart[] = "microphone-start";
inline constexpr char kMicrophoneEnd[] = "microphone-end";
inline constexpr char kMicrophoneUnbound[] = "microphone-unbound";


// kMicrophoneCatalog: the binding's whole microphone list, in order.
bool PackMicrophoneCatalog(const std::vector<MicrophoneDevice>& devices,
                           std::string* payload);
std::optional<std::vector<MicrophoneDevice>> UnpackMicrophoneCatalog(
    const std::string& payload);

bool PackMicrophoneStart(const MicrophoneStreamInfo& info, std::string* payload);
std::optional<MicrophoneStreamInfo> UnpackMicrophoneStart(
    const std::string& payload);

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_CONTROL_H_
