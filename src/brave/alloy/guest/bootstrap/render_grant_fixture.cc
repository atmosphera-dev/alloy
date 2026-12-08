// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace {
int WriteOpenError(const char* path) {
  const int fd = open(path, O_WRONLY | O_CLOEXEC);
  if (fd < 0) return errno;
  close(fd);
  return 0;
}

bool RecordBrowserOpens() {
  const int selected = WriteOpenError("/dev/dri/renderD128");
  const int other = WriteOpenError("/dev/dri/renderD129");
  const int report = open("/dev/shm/alloy-render-grant-fixture", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (report < 0) return false;
  const bool written = dprintf(report, "%d %d %d\n", getpid(), selected, other) > 0;
  return close(report) == 0 && written;
}
}  // namespace

extern "C" int __real_main(int argc, char** argv);
extern "C" int __wrap_main(int argc, char** argv) {
  for (int i = 1; i < argc; ++i)
    if (strncmp(argv[i], "--type=", 7) == 0) return __real_main(argc, argv);
  // Runs after the real bootstrap has installed its rule and exec'd us, but
  // before the real engine entry point reads the sealed launch facts.
  return RecordBrowserOpens() ? __real_main(argc, argv) : 125;
}
