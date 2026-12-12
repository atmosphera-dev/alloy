// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_MUX_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_MUX_H_
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>
namespace alloy::reference {
inline std::vector<std::string> RecordingMuxArguments(const std::string& root,
                                                     uint64_t video_base,
                                                     uint64_t audio_base) {
  const auto origin = std::min(video_base, audio_base);
  auto seconds = [](uint64_t us) { return std::to_string(us / 1000000) + "." +
      std::to_string(1000000 + us % 1000000).substr(1); };
  // Both tracks are already encoded in their final formats. Stream-copy PCM
  // as well as video: an audio decode/filter/encode path can rebase its first
  // frame to zero, losing -itsoffset despite -copyts. Both origins are app
  // admissions; the PCM thereafter runs at its exact sample rate without
  // trimming, padding or resampling to align it to pictures.
  return {"ffmpeg", "-hide_banner", "-nostdin", "-n", "-copyts",
      "-itsoffset", seconds(video_base - origin), "-i", root + "/video.mkv",
      "-itsoffset", seconds(audio_base - origin), "-f", "f32le", "-ar", "48000", "-ac", "2",
      "-i", root + "/audio.f32", "-map", "0:v", "-map", "1:a", "-c", "copy",
      root + "/recording.mkv"};
}
}  // namespace alloy::reference
#endif
