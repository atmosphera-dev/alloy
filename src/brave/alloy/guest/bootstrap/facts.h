// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_BOOTSTRAP_FACTS_H_
#define BRAVE_ALLOY_GUEST_BOOTSTRAP_FACTS_H_

#include "base/process/alloy_guest_runtime.h"

#include <fcntl.h>
#include <linux/memfd.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

// Returns an owned sealed descriptor; only the bootstrap decides which FD to
// pass on exec. The render grant comes from this launch's enforcement result.
static inline int alloy_guest_seal_facts(const char* gpu_adapter,
                                       unsigned int render_granted,
                                       unsigned int inherited_nnp,
                                       int child,
                                       unsigned int developmental) {
  struct alloy_guest_bootstrap_facts facts = {
      .magic = ALLOY_GUEST_FACTS_MAGIC, .process = getpid(),
      .before_engine = 1, .handles_closed = 1, .inherited_nnp = inherited_nnp,
      .owns_browser_control = !child, .developmental_unavailable = developmental,
      .gpu_granted = render_granted, .gpu_adapter = {0}};
  if (gpu_adapter && snprintf(facts.gpu_adapter, sizeof(facts.gpu_adapter), "%s", gpu_adapter) >=
                         (int)sizeof(facts.gpu_adapter)) return -1;
  int fd = (int)syscall(SYS_memfd_create, "alloy-bootstrap", MFD_ALLOW_SEALING);
  if (fd < 0) return -1;
  if (write(fd, &facts, sizeof(facts)) != sizeof(facts) ||
      fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK)) {
    close(fd);
    return -1;
  }
  return fd;
}

#endif  // BRAVE_ALLOY_GUEST_BOOTSTRAP_FACTS_H_
