// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "content/browser/indexed_db/alloy_file_call_watch.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <atomic>
#include <string_view>
#include <utility>

#include "base/check.h"
#include "base/no_destructor.h"
#include "base/synchronization/lock.h"

namespace content::indexed_db {
namespace {
struct State {
  base::Lock lock;
  std::string allowed;
  std::vector<std::string> calls;
  size_t allowed_calls = 0;
};
State& GetState() {
  static base::NoDestructor<State> state;
  return *state;
}
std::atomic<bool> g_watching = false;

void Note(const char* call, const char* path) {
  if (!g_watching.load(std::memory_order_acquire) || !path) return;
  const std::string_view name(path);
  for (const std::string_view system : {"/proc", "/sys", "/dev", "/etc", "/usr", "/lib"})
    if (name.starts_with(system)) return;
  auto& state = GetState();
  base::AutoLock lock(state.lock);
  // The record layer opens its objects relative to a directory it has open. Such
  // names are those of its ciphertext files, never one of a database.
  if (name.starts_with(state.allowed)) ++state.allowed_calls;
  else state.calls.push_back(std::string(call) + " " + std::string(name));
}
void NoteAt(const char* call, int directory, const char* path) {
  if (!g_watching.load(std::memory_order_acquire) || !path) return;
  if (directory == AT_FDCWD || *path == '/') {
    Note(call, path);
    return;
  }
  // Relative to an open directory: resolve it, so only the allowed one passes.
  char link[64], target[4096];
  snprintf(link, sizeof(link), "/proc/self/fd/%d", directory);
  const auto size = readlink(link, target, sizeof(target));
  if (size <= 0) return;
  Note(call, (std::string(target, static_cast<size_t>(size)) + "/" + path).c_str());
}
}  // namespace

AlloyFileCallWatch::AlloyFileCallWatch(const base::FilePath& allowed) {
  CHECK(allowed.IsAbsolute());
  auto& state = GetState();
  {
    base::AutoLock lock(state.lock);
    state.allowed = allowed.value();
    state.calls.clear();
    state.allowed_calls = 0;
  }
  CHECK(!g_watching.exchange(true));
}
AlloyFileCallWatch::~AlloyFileCallWatch() { g_watching = false; }
std::vector<std::string> AlloyFileCallWatch::Take() {
  base::AutoLock lock(GetState().lock);
  return std::exchange(GetState().calls, {});
}
size_t AlloyFileCallWatch::allowed_calls() const {
  base::AutoLock lock(GetState().lock);
  return GetState().allowed_calls;
}

}  // namespace content::indexed_db

using content::indexed_db::Note;
using content::indexed_db::NoteAt;

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreserved-identifier"
#define WATCHED __attribute__((used, visibility("default")))
#define WRAP(result, name, parameters, path, arguments)      \
  extern "C" result __real_##name parameters;                \
  extern "C" WATCHED result __wrap_##name parameters {       \
    Note(#name, path);                                       \
    return __real_##name arguments;                          \
  }
#define WRAP_AT(result, name, parameters, arguments)         \
  extern "C" result __real_##name parameters;                \
  extern "C" WATCHED result __wrap_##name parameters {       \
    NoteAt(#name, at, path);                                 \
    return __real_##name arguments;                          \
  }
#define WRAP_OPEN(name)                                                 \
  extern "C" int __real_##name(const char* path, int flags, ...);       \
  extern "C" WATCHED int __wrap_##name(const char* path, int flags, ...) { \
    va_list list;                                                       \
    va_start(list, flags);                                              \
    const int mode = flags & (O_CREAT | O_TMPFILE) ? va_arg(list, int) : 0; \
    va_end(list);                                                       \
    Note(#name, path);                                                  \
    return __real_##name(path, flags, mode);                            \
  }
#define WRAP_OPENAT(name)                                               \
  extern "C" int __real_##name(int at, const char* path, int flags, ...); \
  extern "C" WATCHED int __wrap_##name(int at, const char* path, int flags, ...) { \
    va_list list;                                                       \
    va_start(list, flags);                                              \
    const int mode = flags & (O_CREAT | O_TMPFILE) ? va_arg(list, int) : 0; \
    va_end(list);                                                       \
    NoteAt(#name, at, path);                                            \
    return __real_##name(at, path, flags, mode);                        \
  }

WRAP_OPEN(open)
WRAP_OPEN(open64)
WRAP_OPENAT(openat)
WRAP_OPENAT(openat64)
WRAP(int, creat, (const char* path, mode_t mode), path, (path, mode))
WRAP(int, creat64, (const char* path, mode_t mode), path, (path, mode))
WRAP(FILE*, fopen, (const char* path, const char* mode), path, (path, mode))
WRAP(FILE*, fopen64, (const char* path, const char* mode), path, (path, mode))
// The C library of the build still implements the stat family with these.
WRAP(int, __xstat, (int version, const char* path, struct stat* out), path, (version, path, out))
WRAP(int, __xstat64, (int version, const char* path, struct stat64* out), path, (version, path, out))
WRAP(int, __lxstat, (int version, const char* path, struct stat* out), path, (version, path, out))
WRAP(int, __lxstat64, (int version, const char* path, struct stat64* out), path, (version, path, out))
WRAP_AT(int, __fxstatat, (int version, int at, const char* path, struct stat* out, int flags),
        (version, at, path, out, flags))
WRAP_AT(int, __fxstatat64, (int version, int at, const char* path, struct stat64* out, int flags),
        (version, at, path, out, flags))
WRAP(int, access, (const char* path, int mode), path, (path, mode))
WRAP_AT(int, faccessat, (int at, const char* path, int mode, int flags), (at, path, mode, flags))
WRAP(int, mkdir, (const char* path, mode_t mode), path, (path, mode))
WRAP(int, rmdir, (const char* path), path, (path))
WRAP(int, unlink, (const char* path), path, (path))
WRAP_AT(int, unlinkat, (int at, const char* path, int flags), (at, path, flags))
WRAP(int, rename, (const char* path, const char* to), path, (path, to))
WRAP(DIR*, opendir, (const char* path), path, (path))
WRAP(int, statvfs, (const char* path, struct statvfs* out), path, (path, out))
WRAP(int, statvfs64, (const char* path, struct statvfs64* out), path, (path, out))
WRAP(int, truncate, (const char* path, off_t size), path, (path, size))
WRAP(int, truncate64, (const char* path, off64_t size), path, (path, size))
#pragma clang diagnostic pop
