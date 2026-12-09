// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PLAYER_IO_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PLAYER_IO_H_

#include <filesystem>
#include <fstream>

namespace alloy::reference {
inline bool CreateOutputDirectory(const std::filesystem::path& root) {
  std::error_code error;
  return std::filesystem::create_directories(root, error) && !error;
}

inline bool ClosePlaybackEvidence(std::ofstream& evidence) {
  evidence.close();
  return static_cast<bool>(evidence);
}
}  // namespace alloy::reference

#endif
