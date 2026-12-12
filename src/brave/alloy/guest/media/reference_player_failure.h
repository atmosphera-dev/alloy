// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PLAYER_FAILURE_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PLAYER_FAILURE_H_
#include <atomic>
#include <condition_variable>
#include <mutex>
namespace alloy::reference {
template <typename Lockable>
bool PublishPlayerFailure(Lockable& mutex, std::condition_variable& cv, std::atomic<bool>& failed) {
  bool first;
  {
    // Pair with the wait's predicate check so failure cannot be published
    // between that check and the wait releasing the mutex.
    std::lock_guard lock(mutex);
    first = !failed.exchange(true);
  }
  cv.notify_all();
  return first;
}
}  // namespace alloy::reference
#endif
