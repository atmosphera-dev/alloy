// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_ACQUIRE_FENCE_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_ACQUIRE_FENCE_H_

#include <cerrno>
#include <poll.h>

namespace alloy::reference {
inline bool WaitForReadbackAcquireFence(int fd, decltype(&poll) wait = poll) {
  if (fd < 0) return false;
  pollfd fence{fd, POLLIN, 0};
  int observed;
  do { observed = wait(&fence, 1, 1000); } while (observed < 0 && errno == EINTR);
  return observed == 1 && (fence.revents & POLLIN) && !(fence.revents & (POLLERR | POLLNVAL));
}
}  // namespace alloy::reference

#endif
