// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Statically linked Linux entry. No libcef, C++ runtime, toolkit or plugins.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "base/process/alloy_guest_runtime.h"
#include "brave/alloy/guest/linux_lock/protection.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/memfd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

int alloy_guest_supervise(const char* bootstrap);
int alloy_guest_wait_owner(const char* bootstrap);

static int teardown_probe(void) {
  ssize_t sent;
  do { sent = send(ALLOY_GUEST_CONTROL_FD, "P", 1, MSG_NOSIGNAL); }
  while (sent < 0 && errno == EINTR);
  if (sent != 1) return 125;
  char byte;
  ssize_t count;
  do { count = recv(ALLOY_GUEST_CONTROL_FD, &byte, 1, MSG_TRUNC); }
  while (count < 0 && errno == EINTR);
  return count == 0 ? 0 : 125;
}

static int granted(int fd, int supervisor, int child) {
  if (supervisor && (fd == ALLOY_GUEST_PARENT_FD || fd == ALLOY_GUEST_WAIT_STATUS_FD))
    return 1;
  if (alloy_lock_preserves(fd))
    return 1;
  if (fd == ALLOY_GUEST_REGISTRATION_FD)
    return !supervisor;
  if (fd == ALLOY_GUEST_CONTROL_FD)
    return !child;
  if (fd == ALLOY_GUEST_RESOURCE_FD)
    return !child;
  if (!child)
    return 0;
  // This is a local launch manifest of capabilities already remapped by
  // Chromium, not serialized process/resource identity in the session protocol.
  const char* list = getenv("ALLOY_GUEST_PRESERVE_FDS");
  while (list && *list) {
    char* end;
    errno = 0;
    long number = strtol(list, &end, 10);
    if (errno || end == list || number < 0 || number > INT_MAX ||
        (*end && *end != ','))
      return 0;
    if (number == fd)
      return 1;
    list = *end ? end + 1 : end;
  }
  return 0;
}

static int close_ungranted(int supervisor, int child) {
  DIR* directory = opendir("/proc/self/fd");
  if (!directory)
    return 0;
  int directory_fd = dirfd(directory);
  struct dirent* entry;
  int valid = 1;
  for (;;) {
    errno = 0;
    entry = readdir(directory);
    if (!entry) {
      valid = errno == 0;
      break;
    }
    char* end;
    errno = 0;
    long number = strtol(entry->d_name, &end, 10);
    if (errno || entry->d_name == end || *end || number < 3 ||
        number > INT_MAX || number == directory_fd)
      continue;
    if (!granted((int)number, supervisor, child) && close((int)number)) {
      valid = 0;
      break;
    }
  }
  return closedir(directory) == 0 && valid;
}

static int sanitize_environment(void) {
  const char* names[] = {"PATH", "LANG", "HOME", "TMPDIR", "XDG_CONFIG_HOME",
      "XDG_CACHE_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_RUNTIME_DIR",
      "ALLOY_GUEST_RUNTIME", "ALLOY_GUEST_BOOTSTRAP", "GSETTINGS_BACKEND",
       "GIO_USE_VFS", "DBUS_SYSTEM_BUS_ADDRESS", "NO_AT_BRIDGE",
       "MESA_SHADER_CACHE_DISABLE", "__GL_SHADER_DISK_CACHE",
       "ALLOY_GUEST_SCRATCH_FD", "ALLOY_GUEST_LOCK_ABI", "ALLOY_GUEST_CEF_ROOT",
        "ALLOY_GUEST_DEVELOPMENTAL_UNAVAILABLE",
        "ALLOY_GUEST_GPU_ADAPTER",
      "FONTCONFIG_FILE", "ALLOY_GUEST_PRESERVE_FDS",
      // Chromium's namespace_sandbox.cc sets these on its child launch. They
      // preserve its native boot/sandbox handshake, not app-supplied authority.
      // The initial app -> supervisor allowlist never copies them from the app.
      "SBX_USER_NS", "SBX_PID_NS", "SBX_NET_NS"};
  char* values[sizeof(names) / sizeof(names[0])];
  memset(values, 0, sizeof(values));
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
    const char* value = getenv(names[i]);
    if (value && !(values[i] = strdup(value)))
      return 0;
  }
  if (clearenv())
    return 0;
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
    if (values[i]) {
      if (setenv(names[i], values[i], 1))
        return 0;
      free(values[i]);
    }
  }
  return 1;
}

int main(int argc, char** argv) {
  unsigned int inherited_nnp = (unsigned int)prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0);
  int gated = argc == 3 && strcmp(argv[1], "--alloy-supervisor") == 0 &&
              strcmp(argv[2], ALLOY_GUEST_WAIT_GATE_ARGUMENT) == 0;
  int wait_owner = argc == 2 && strcmp(argv[1], ALLOY_GUEST_WAIT_OWNER_ARGUMENT) == 0;
  int probe = argc == 2 && strcmp(argv[1], ALLOY_GUEST_TEARDOWN_PROBE_ARGUMENT) == 0;
  if (argc >= 2 && strcmp(argv[1], "--alloy-supervisor") == 0 && !gated)
    return 125;  // No ungated path around enclosure custody, including fixtures.
  int supervisor = gated || wait_owner || probe;
  int child = 0;
  for (int i = 1; i < argc; ++i) {
    if (strncmp(argv[i], "--type=", 7) == 0)
      child = 1;
    // Public debugging and sandbox-disable flags are never a guest fallback.
    if (strncmp(argv[i], "--remote-debugging", 18) == 0 ||
        strcmp(argv[i], "--no-sandbox") == 0 ||
        strcmp(argv[i], "--disable-gpu-sandbox") == 0)
      return 125;
  }
  char executable[PATH_MAX];
  ssize_t length = readlink("/proc/self/exe", executable, sizeof(executable) - 1);
  if (length <= 0 || (size_t)length >= sizeof(executable) - 1)
    return 125;
  executable[length] = 0;
  struct rlimit no_core = {0, 0};
  if (setrlimit(RLIMIT_CORE, &no_core) || !close_ungranted(supervisor, child) ||
      !sanitize_environment())
    return 125;
  int null_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
  if (null_fd < 0)
    return 125;
  for (int i = 0; i < 3; ++i) {
    if (dup2(null_fd, i) < 0)
      return 125;
  }
  if (null_fd > 2)
    close(null_fd);
  if (wait_owner)
    return alloy_guest_wait_owner(executable);
  if (probe)
    return teardown_probe();
  if (gated) {
    struct ucred parent = {0, 0, 0};
    socklen_t size = sizeof(parent);
    if (getppid() != 1 ||
        getsockopt(ALLOY_GUEST_WAIT_STATUS_FD, SOL_SOCKET, SO_PEERCRED, &parent, &size) ||
        size != sizeof(parent) || parent.pid != 1 || parent.uid != getuid())
      return 125;
    char grant;
    ssize_t count;
    do { count = recv(ALLOY_GUEST_WAIT_STATUS_FD, &grant, 1, MSG_TRUNC); }
    while (count < 0 && errno == EINTR);
    close(ALLOY_GUEST_WAIT_STATUS_FD);
    if (count != 1 || grant != 'G') return count == 0 ? 0 : 125;
  }
  if (supervisor)
    return alloy_guest_supervise(executable);
  if (!alloy_guest_is_runtime() || !alloy_guest_register_runtime(1))
    return 125;
  // This is supplementary to the liveness channel, never its replacement.
  if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() == 1)
    return 125;
  // Ordinary entries inherit both the kernel domain and managed writer paths.
  // Only initial/external entries borrow the supervisor's RAM setup descriptor.
  // Landlock itself pins its grant; keeping an open directory in the engine
  // would bypass Chromium's chroot and fail its mandatory open-directory check.
  int needs_setup = !getenv("ALLOY_GUEST_LOCK_ABI");
  const char* selected = getenv("ALLOY_GUEST_DEVELOPMENTAL_UNAVAILABLE");
  const char* gpu_adapter = getenv("ALLOY_GUEST_GPU_ADAPTER");
  int developmental = selected && !strcmp(selected, "1");
  int render_granted = 0;
  if (needs_setup) {
    if (!alloy_lock_writer_paths()) return 125;
    if (developmental) {
      // Explicit app-selected absence of enforcement, not a failed-lock retry.
      // Retain Chromium's no_new_privs/userns route and all runtime supervision.
      if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) ||
          setenv("ALLOY_GUEST_LOCK_ABI", "0", 1)) return 125;
    } else if (!alloy_lock_enforce(gpu_adapter, &render_granted)) {
      return 125;
    }
  }
  if (!alloy_lock_drop_setup_capability()) return 125;
  struct alloy_guest_bootstrap_facts facts = {
      .magic = ALLOY_GUEST_FACTS_MAGIC, .process = getpid(),
      .before_engine = 1, .handles_closed = 1, .inherited_nnp = inherited_nnp,
      .owns_browser_control = !child, .developmental_unavailable = developmental,
      .gpu_granted = render_granted};
  if (gpu_adapter && snprintf(facts.gpu_adapter, sizeof(facts.gpu_adapter), "%s", gpu_adapter) >=
                         (int)sizeof(facts.gpu_adapter)) return 125;
  int facts_fd = (int)syscall(SYS_memfd_create, "alloy-bootstrap", MFD_ALLOW_SEALING);
  if (facts_fd < 0 || write(facts_fd, &facts, sizeof(facts)) != sizeof(facts) ||
      fcntl(facts_fd, F_ADD_SEALS,
            F_SEAL_SEAL | F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK) ||
      (facts_fd != ALLOY_GUEST_FACTS_FD &&
       dup2(facts_fd, ALLOY_GUEST_FACTS_FD) < 0))
    return 125;
  if (facts_fd != ALLOY_GUEST_FACTS_FD)
    close(facts_fd);
  // The private endpoint must survive this one fixed exec. The CEF runtime
  // arms it again before entering a role and marks it close-on-exec afterwards.
  if (fcntl(ALLOY_GUEST_LIVENESS_FD, F_SETFD, 0))
    return 125;
  char* separator = strrchr(executable, '/');
  if (!separator || (size_t)(separator - executable) + 20 >= sizeof(executable))
    return 125;
  strcpy(separator + 1, "alloy_guest_engine");
  argv[0] = executable;
  execv(executable, argv);
  return 125;
}
