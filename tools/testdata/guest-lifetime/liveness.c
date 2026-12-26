// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// The real runtime registration against a minimal supervisor. A late event for
// the acknowledgement is raised on purpose instead of waiting for the kernel to
// deliver one. Usage: alloy_liveness_probe CASE | handshakes COUNT
#define _GNU_SOURCE
#include "base/process/alloy_guest_runtime.h"
#include "brave/alloy/guest/bootstrap/facts.h"
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

enum { kToParent = 202, kFromParent = 203 };

static int is(const char* selected, const char* expected) {
  return !strcmp(selected, expected);
}

static void put(int fd, char byte) { assert(write(fd, &byte, 1) == 1); }

static char take(int fd) {
  char byte = 0;
  ssize_t count;
  do { count = read(fd, &byte, 1); } while (count < 0 && errno == EINTR);
  return count == 1 ? byte : 0;
}

static void late_acknowledgement_event(void) {
  assert(!kill(getpid(), SIGRTMIN + 6));
  assert(!kill(getpid(), SIGIO));
}

static void set_blocked(int how) {
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGRTMIN + 6);
  sigaddset(&signals, SIGIO);
  assert(!sigprocmask(how, &signals, NULL));
}

static void child(const char* selected, const char* executable) {
  assert(!prctl(PR_SET_PDEATHSIG, SIGKILL));
  if (!alloy_guest_register_runtime(1)) _exit(3);
  if (is(selected, "handshakes")) {
    usleep(500);
    _exit(0);
  }
  if (is(selected, "late-event")) {
    errno = ENOTTY;
    late_acknowledgement_event();
    _exit(errno == ENOTTY ? 0 : 4);
  }
  if (is(selected, "restart")) {
    char byte = 0;
    put(kToParent, 'R');
    _exit(read(kFromParent, &byte, 1) == 1 && byte == 'G' ? 0 : 5);
  }
  if (!strncmp(selected, "late-event-with-", 16)) {
    // Both wait together, so one delivery has to account for both.
    set_blocked(SIG_BLOCK);
    late_acknowledgement_event();
    put(kToParent, 'R');
    assert(take(kFromParent) == 'G');
    set_blocked(SIG_UNBLOCK);
    _exit(0);
  }
  if (!strncmp(selected, "exec", 4)) {
    // The part of the engine start in which no handler exists.
    int facts = alloy_guest_seal_facts(NULL, 0, 0, 0, 0);
    assert(facts >= 0 && dup2(facts, ALLOY_GUEST_FACTS_FD) >= 0);
    char* arguments[] = {(char*)executable, "engine", (char*)selected, NULL};
    alloy_guest_exec_runtime(executable, arguments);
    _exit(6);
  }
  put(kToParent, 'R');
  for (;;) pause();
}

static void engine(const char* selected) {
  // Between exec and the first engine code.
  late_acknowledgement_event();
  if (is(selected, "exec-with-end")) {
    put(kToParent, 'R');
    assert(take(kFromParent) == 'G');
  }
  alloy_guest_initialize_runtime();
  _exit(0);
}

static int admit(int registration) {
  uint32_t packet[2];
  struct iovec io = {packet, sizeof(packet)};
  union { struct cmsghdr alignment; char bytes[CMSG_SPACE(sizeof(int))]; } control;
  struct msghdr message = {0};
  message.msg_iov = &io;
  message.msg_iovlen = 1;
  message.msg_control = control.bytes;
  message.msg_controllen = sizeof(control.bytes);
  assert(recvmsg(registration, &message, MSG_CMSG_CLOEXEC) == sizeof(packet));
  assert(packet[0] == ALLOY_GUEST_REGISTRATION_MAGIC && CMSG_FIRSTHDR(&message));
  int endpoint;
  memcpy(&endpoint, CMSG_DATA(CMSG_FIRSTHDR(&message)), sizeof(endpoint));
  assert(send(endpoint, "A", 1, MSG_NOSIGNAL) == 1);
  return endpoint;
}

static void wait_until_sleeping_or_gone(pid_t process) {
  char path[64], state = 0;
  snprintf(path, sizeof(path), "/proc/%d/stat", process);
  while (state != 'S' && state != 'Z') {
    FILE* input = fopen(path, "r");
    assert(input && fscanf(input, "%*d (%*[^)]) %c", &state) == 1);
    fclose(input);
    usleep(1000);
  }
}

// Returns the exit code of the runtime, or 1000 plus the signal that ended it.
static int run(const char* selected, const char* executable) {
  int registration[2], up[2], down[2];
  assert(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, registration));
  assert(!pipe2(up, O_CLOEXEC) && !pipe2(down, O_CLOEXEC));
  pid_t process = fork();
  assert(process >= 0);
  if (!process) {
    assert(dup2(registration[1], ALLOY_GUEST_REGISTRATION_FD) >= 0);
    assert(dup2(up[1], kToParent) >= 0 && dup2(down[0], kFromParent) >= 0);
    child(selected, executable);
  }
  close(registration[1]);
  close(up[1]);
  close(down[0]);
  int endpoint = admit(registration[0]);
  int ends = is(selected, "end") || is(selected, "late-event-with-end") ||
             is(selected, "exec-with-end");
  int traffic = is(selected, "traffic") || is(selected, "late-event-with-traffic");
  if (ends || traffic) {
    assert(take(up[0]) == 'R');
    if (ends) close(endpoint);
    else assert(send(endpoint, "X", 1, MSG_NOSIGNAL) == 1);
    if (!is(selected, "end") && !is(selected, "traffic")) put(down[1], 'G');
  } else if (is(selected, "restart")) {
    assert(take(up[0]) == 'R');
    wait_until_sleeping_or_gone(process);
    assert(!kill(process, SIGRTMIN + 6));
    wait_until_sleeping_or_gone(process);
    // The reader is gone if the event interrupted it. Its exit code says so.
    signal(SIGPIPE, SIG_IGN);
    ssize_t written = write(down[1], "G", 1);
    assert(written == 1 || errno == EPIPE);
  }
  int status;
  assert(waitpid(process, &status, 0) == process);
  if (!ends) close(endpoint);
  close(registration[0]);
  close(up[0]);
  close(down[1]);
  return WIFSIGNALED(status) ? 1000 + WTERMSIG(status) : WEXITSTATUS(status);
}

int main(int argc, char** argv) {
  assert(argc >= 2);
  if (argc == 3 && is(argv[1], "engine")) engine(argv[2]);
  assert(!setenv("ALLOY_GUEST_RUNTIME", "1", 1));
  char executable[4096];
  ssize_t size = readlink("/proc/self/exe", executable, sizeof(executable) - 1);
  assert(size > 0);
  executable[size] = 0;
  if (is(argv[1], "handshakes")) {
    assert(argc == 3);
    int count = atoi(argv[2]), failed = 0;
    for (int i = 0; i < count; ++i) failed += run(argv[1], executable) != 0;
    printf("%d of %d\n", failed, count);
    return 0;
  }
  printf("%d\n", run(argv[1], executable));
  return 0;
}
