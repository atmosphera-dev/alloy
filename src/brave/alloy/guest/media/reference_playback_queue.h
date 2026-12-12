// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PLAYBACK_QUEUE_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PLAYBACK_QUEUE_H_
#include <atomic>
#include <deque>
namespace alloy::reference {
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
