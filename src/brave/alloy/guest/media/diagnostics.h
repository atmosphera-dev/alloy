// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_DIAGNOSTICS_H_
#define BRAVE_ALLOY_GUEST_MEDIA_DIAGNOSTICS_H_

#include <optional>
#include <string>
#include <vector>

namespace media {
struct MediaLogRecord;
}

namespace alloy::guest::media {

inline constexpr char kDiagnosticOptIn[] = "ALLOY_ARK_MEDIA_DIAGNOSTICS";
inline constexpr char kDiagnosticToken[] = "ark-media-diagnostics-v1";
inline constexpr char kDiagnosticLinePrefix[] = "GUEST_MEDIA_DIAGNOSTIC ";

// Only selected fields of known Chromium record types cross the control lane.
std::vector<std::string> EncodeDiagnostics(int render_process_id,
                                          const ::media::MediaLogRecord& record);

// Validates the private wire fields before any output in the app process.
std::optional<std::string> DiagnosticJson(const std::string& payload);

}  // namespace alloy::guest::media
#endif  // BRAVE_ALLOY_GUEST_MEDIA_DIAGNOSTICS_H_
