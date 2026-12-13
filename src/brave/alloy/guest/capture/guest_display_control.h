// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_GUEST_DISPLAY_CONTROL_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_GUEST_DISPLAY_CONTROL_H_

#include <optional>
#include <string>
#include <utility>

#include "brave/alloy/guest/capture/display_broker.h"
#include "brave/alloy/guest/capture/guest_capture_control.h"

namespace alloy::capture {

// App -> guest calls. Started, fail, mute and frames reuse the camera's
// kind-neutral payloads (owner plus settings, failure, flag or frame notice).
inline constexpr auto& kDisplayBind = guest::kDisplayBindOperation;
inline constexpr char kDisplayConsent[] = "display-consent";
inline constexpr char kDisplayStarted[] = "display-started";
inline constexpr char kDisplayFail[] = "display-fail";
inline constexpr char kDisplayMute[] = "display-mute";
// The app ends the stream (REVOKED), or reports a late device failure.
inline constexpr char kDisplayStop[] = "display-stop";
inline constexpr char kDisplayDeviceError[] = "display-device-error";
// Display audio: the app's Started answer travels with its sealed PCM ring
// (guest::kDisplayAudioRingOperation); a Fail uses kDisplayFail. Packets
// name one ring credit each, as the microphone's do.
inline constexpr char kDisplayAudioPacket[] = "display-audio-packet";
// Guest -> app events. Request and stream endings reuse the camera payloads.
inline constexpr char kDisplayRequest[] = "display-request";
inline constexpr char kDisplayRequestEnded[] = "display-request-ended";
inline constexpr char kDisplayStart[] = "display-start";
// The display audio stream of the same source; payload as kDisplayStart.
inline constexpr char kDisplayAudioStart[] = "display-audio-start";
inline constexpr char kDisplayRefresh[] = "display-refresh";
inline constexpr char kDisplayEnd[] = "display-end";
inline constexpr char kDisplayUnbound[] = "display-unbound";

bool PackDisplayRequest(const DisplayRequestInfo& info, std::string* payload);
std::optional<DisplayRequestInfo> UnpackDisplayRequest(const std::string& payload);

// No selection denies.
bool PackDisplayConsent(guest::Owner owner,
                        const std::optional<DisplaySelection>& selection,
                        std::string* payload);
std::optional<std::pair<guest::Owner, std::optional<DisplaySelection>>>
UnpackDisplayConsent(const std::string& payload);

bool PackDisplayStart(const DisplayStreamInfo& info, std::string* payload);
std::optional<DisplayStreamInfo> UnpackDisplayStart(const std::string& payload);

// The metadata of the app's display audio ring: its stream and the app's
// valid Started settings (channels, capacity).
bool PackDisplayAudioRing(guest::Owner owner,
                          const AudioStartSettings& settings,
                          std::string* payload);
std::optional<std::pair<guest::Owner, AudioStartSettings>>
UnpackDisplayAudioRing(const std::string& payload);

// Refresh, stop and device error name only the stream's exact owner.
bool PackDisplayOwner(guest::Owner owner, std::string* payload);
std::optional<guest::Owner> UnpackDisplayOwner(const std::string& payload);

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_GUEST_DISPLAY_CONTROL_H_
