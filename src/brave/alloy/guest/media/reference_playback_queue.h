// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PLAYBACK_QUEUE_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PLAYBACK_QUEUE_H_
#include <atomic>
#include <deque>
#include <mutex>
namespace alloy::reference {
class PlayerQueueLocks {
 public:
  std::mutex& StateMutex() { return state_; }
  std::mutex& PlaybackMutex() { return playback_; }
  std::mutex& RecorderAudioMutex() { return recorder_audio_; }

 private:
  // Display and video work share state_, but neither audio queue waits on it.
  std::mutex state_, playback_, recorder_audio_;
};

// Called under the audio admission mutex. Release retired leases after unlock.
template <typename Packet>
bool AbandonPlayback(std::atomic<bool>& output_lost, std::deque<Packet>& queued,
                     std::deque<Packet>& retired) {
  if (output_lost.exchange(true)) return false;
  retired.swap(queued);
  return true;
}
}  // namespace alloy::reference
#endif
