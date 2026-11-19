// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_AUDIO_OUTPUT_H_
#define BRAVE_ALLOY_GUEST_MEDIA_AUDIO_OUTPUT_H_
#include "media/audio/fake_audio_manager.h"
namespace media {
// A virtual output from the audio-manager factory's first branch, before any
// Pulse/ALSA/CRAS constructor or device enumeration. The upstream timer-backed
// output drives Chromium's mixer while CEF captures each tab for the app.
// It stays virtual before capture starts and after capture fails/stops.
class AlloyGuestAudioManager final : public FakeAudioManager {
 public:
  AlloyGuestAudioManager(std::unique_ptr<AudioThread> thread, AudioLogFactory* logs);
  bool HasAudioOutputDevices() override;
  bool HasAudioInputDevices() override;
  const std::string_view GetName() override;
  AudioInputStream* MakeLinearInputStream(const AudioParameters&, const std::string&,
                                          const LogCallback&) override;
  AudioInputStream* MakeLowLatencyInputStream(const AudioParameters&, const std::string&,
                                              const LogCallback&) override;
  AudioOutputStream* MakeLowLatencyOutputStream(const AudioParameters&, const std::string&,
                                                const LogCallback&) override;
 protected:
  bool GetAudioInputDeviceNames(AudioDeviceNames*) override;
  bool GetAudioOutputDeviceNames(AudioDeviceNames*) override;
  AudioParameters GetPreferredOutputStreamParameters(const std::string&,
                                                      const AudioParameters&) override;
};
}  // namespace media
#endif
