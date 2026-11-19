// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/audio_output.h"
#include <utility>
#include "media/audio/audio_device_description.h"
#include "media/base/channel_layout.h"
namespace media {
AlloyGuestAudioManager::AlloyGuestAudioManager(std::unique_ptr<AudioThread> thread,
                                               AudioLogFactory* logs)
    : FakeAudioManager(std::move(thread), logs) {}
bool AlloyGuestAudioManager::HasAudioOutputDevices() { return true; }
bool AlloyGuestAudioManager::HasAudioInputDevices() { return false; }
const std::string_view AlloyGuestAudioManager::GetName() { return "AlloyGuestAppOnly"; }
AudioInputStream* AlloyGuestAudioManager::MakeLinearInputStream(
    const AudioParameters&, const std::string&, const LogCallback&) { return nullptr; }
AudioInputStream* AlloyGuestAudioManager::MakeLowLatencyInputStream(
    const AudioParameters&, const std::string&, const LogCallback&) { return nullptr; }
AudioOutputStream* AlloyGuestAudioManager::MakeLowLatencyOutputStream(
    const AudioParameters& params, const std::string& id, const LogCallback& logs) {
  if (!id.empty() && id != AudioDeviceDescription::kDefaultDeviceId &&
      id != AudioDeviceDescription::kCommunicationsDeviceId) return nullptr;
  return FakeAudioManager::MakeLowLatencyOutputStream(params, id, logs);
}
bool AlloyGuestAudioManager::GetAudioInputDeviceNames(AudioDeviceNames*) { return true; }
bool AlloyGuestAudioManager::GetAudioOutputDeviceNames(AudioDeviceNames* names) {
  names->push_back(AudioDeviceName("Alloy app output", AudioDeviceDescription::kDefaultDeviceId));
  return true;
}
AudioParameters AlloyGuestAudioManager::GetPreferredOutputStreamParameters(
    const std::string&, const AudioParameters& input) {
  if (input.IsValid())
    return AudioParameters(AudioParameters::AUDIO_PCM_LOW_LATENCY,
        input.channel_layout_config(), input.sample_rate(), input.frames_per_buffer());
  return AudioParameters(AudioParameters::AUDIO_PCM_LOW_LATENCY,
                          ChannelLayoutConfig::Stereo(), 48000, 480);
}
}  // namespace media
