// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/reference_receipts.h"

#include <array>
#include <barrier>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>

#include <sys/stat.h>

namespace {
using alloy::reference::ReferenceReceipts;

enum class OpenFailure { kNone, kAllocation, kMapping };
OpenFailure open_failure = OpenFailure::kNone;
std::filesystem::path opening_path;
bool published_while_opening = false;

struct Fallback {
  int tmpfile_error = 0;
  int proc_link_error = 0;
  bool replace_paths = false;
  std::filesystem::path temp_path;
  bool checked_temp = false;
};
Fallback* fallback = nullptr;

void ObserveReceiptPath() {
  published_while_opening |=
      !opening_path.empty() && std::filesystem::exists(opening_path);
}

void ReplacePathsBeforeFailure() {
  if (!fallback || !fallback->replace_paths || fallback->temp_path.empty()) return;
  std::filesystem::remove(fallback->temp_path);
  std::ofstream(fallback->temp_path) << "replacement temp\n";
  std::ofstream(opening_path) << "replacement final\n";
}
}  // namespace

// Link with -Wl,--wrap=openat,--wrap=linkat,--wrap=fstatat,--wrap=posix_fallocate,--wrap=mmap.
extern "C" int __real_openat(int dir, const char* name, int flags, ...);
extern "C" int __wrap_openat(int dir, const char* name, int flags, ...) {
  const bool anonymous = (flags & O_TMPFILE) == O_TMPFILE;
  if (fallback && anonymous && fallback->tmpfile_error) {
    errno = fallback->tmpfile_error;
    return -1;
  }
  if (!anonymous && !(flags & O_CREAT)) return __real_openat(dir, name, flags);
  va_list args;
  va_start(args, flags);
  const auto mode = va_arg(args, mode_t);
  va_end(args);
  const int fd = __real_openat(dir, name, flags, mode);
  if (fallback && !anonymous && fd >= 0)
    fallback->temp_path = opening_path.parent_path() / name;
  return fd;
}

extern "C" int __real_linkat(int old_dir, const char* old_path, int new_dir,
                             const char* new_path, int flags);
extern "C" int __wrap_linkat(int old_dir, const char* old_path, int new_dir,
                             const char* new_path, int flags) {
  if (fallback && fallback->proc_link_error &&
      std::string_view(old_path).starts_with("/proc/self/fd/")) {
    errno = fallback->proc_link_error;
    return -1;
  }
  return __real_linkat(old_dir, old_path, new_dir, new_path, flags);
}

extern "C" int __real_fstatat(int dir, const char* name, struct stat* st, int flags);
extern "C" int __wrap_fstatat(int dir, const char* name, struct stat* st, int flags) {
  const int result = __real_fstatat(dir, name, st, flags);
  if (fallback && result == 0 && flags == AT_SYMLINK_NOFOLLOW &&
      fallback->temp_path.filename() == name) {
    fallback->checked_temp = true;
    errno = EIO;  // Successful cleanup syscalls need not preserve errno.
  }
  return result;
}

extern "C" int __real_posix_fallocate(int fd, off_t offset, off_t length);
extern "C" int __wrap_posix_fallocate(int fd, off_t offset, off_t length) {
  ObserveReceiptPath();
  if (open_failure == OpenFailure::kAllocation) {
    ReplacePathsBeforeFailure();
    return ENOSPC;
  }
  return __real_posix_fallocate(fd, offset, length);
}

extern "C" void* __real_mmap(void* address, size_t length, int prot,
                             int flags, int fd, off_t offset);
extern "C" void* __wrap_mmap(void* address, size_t length, int prot,
                             int flags, int fd, off_t offset) {
  ObserveReceiptPath();
  if (open_failure == OpenFailure::kMapping) {
    ReplacePathsBeforeFailure();
    errno = ENOMEM;
    return MAP_FAILED;
  }
  return __real_mmap(address, length, prot, flags, fd, offset);
}

namespace {
bool CheckRetryAfterFailure(const std::filesystem::path& path,
                            OpenFailure failure, int expected_errno) {
  ReferenceReceipts receipts;
  open_failure = failure;
  opening_path = path;
  published_while_opening = false;
  const bool opened = receipts.Open(path.c_str(), 1);
  const int error = errno;
  open_failure = OpenFailure::kNone;
  opening_path.clear();

  const bool leaked = std::filesystem::exists(path);
  const bool retried = !opened && receipts.Open(path.c_str(), 1);
  if (!opened && error == expected_errno && !published_while_opening && !leaked && retried &&
      receipts.Seal()) {
    return true;
  }
  std::fprintf(stderr,
               "FAIL: open failure %d: opened=%d errno=%d published early=%d leaked=%d retry=%d\n",
               expected_errno, opened, error, published_while_opening, leaked, retried);
  return false;
}

bool HasContent(const std::filesystem::path& path, std::string_view expected) {
  std::ifstream input(path);
  std::string content;
  return std::getline(input, content) && content == expected &&
         input.peek() == std::char_traits<char>::eof();
}

bool CheckExistingFile(const std::filesystem::path& path) {
  std::ofstream(path) << "existing receipt\n";
  ReferenceReceipts receipts;
  const bool opened = receipts.Open(path.c_str(), 1);
  const int error = errno;
  if (!opened && error == EEXIST && HasContent(path, "existing receipt")) {
    return true;
  }
  std::fputs("FAIL: exclusive open did not preserve the existing receipt\n", stderr);
  return false;
}

bool ReadPublishedReceipt(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  ReferenceReceipts::Header header;
  ReferenceReceipts::Record record;
  return input.read(reinterpret_cast<char*>(&header), sizeof(header)) &&
         input.read(reinterpret_cast<char*>(&record), sizeof(record)) &&
         input.peek() == std::char_traits<char>::eof() &&
         header.magic == ReferenceReceipts::kMagic && header.capacity == 1 &&
         header.committed == 1 && header.sealed == 2 && record.published == 1 &&
         record.size == 7 && std::string_view(record.payload, 7) == "receipt";
}

bool CheckFallback(const std::filesystem::path& directory,
                   Fallback scenario,
                   OpenFailure failure,
                   int expected_errno) {
  std::filesystem::create_directory(directory);
  const auto path = directory / "receipt.bin";
  const bool existing = expected_errno == EEXIST;
  if (existing) std::ofstream(path) << "existing receipt\n";

  ReferenceReceipts receipts;
  fallback = &scenario;
  opening_path = path;
  open_failure = failure;
  published_while_opening = false;
  const bool opened = receipts.Open(path.c_str(), 1);
  const int error = errno;
  open_failure = OpenFailure::kNone;
  opening_path.clear();
  fallback = nullptr;

  size_t count = 0;
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    (void)entry;
    ++count;
  }
  bool correct = !scenario.temp_path.empty() && scenario.checked_temp &&
                 scenario.temp_path.filename().string().starts_with(".") &&
                 scenario.temp_path != path && (existing || !published_while_opening);
  if (!expected_errno) {
    correct &= opened && receipts.Post("receipt") && receipts.Seal() &&
               ReadPublishedReceipt(path) && count == 1;
  } else {
    correct &= !opened && error == expected_errno;
    if (scenario.replace_paths) {
      correct &= count == 2 && HasContent(path, "replacement final") &&
                 HasContent(scenario.temp_path, "replacement temp");
    } else if (existing) {
      correct &= count == 1 && HasContent(path, "existing receipt");
    } else {
      correct &= count == 0;
    }
  }
  std::fprintf(correct ? stdout : stderr,
               "%s: %s (opened=%d errno=%d early=%d checked=%d entries=%zu)\n",
               correct ? "PASS" : "FAIL", directory.filename().c_str(), opened,
               error, published_while_opening, scenario.checked_temp, count);
  return correct;
}

bool CheckConcurrentPrefix(const std::filesystem::path& path) {
  constexpr uint64_t kRounds = 32768;
  constexpr uint64_t kWriters = 4;
  constexpr uint64_t kCapacity = kRounds * kWriters;
  ReferenceReceipts receipts;
  if (!receipts.Open(path.c_str(), kCapacity)) {
    std::perror("Open receipt test file");
    return false;
  }
  const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  void* map = mmap(nullptr, sizeof(ReferenceReceipts::Header), PROT_READ, MAP_SHARED, fd, 0);
  close(fd);
  if (map == MAP_FAILED) return false;
  auto& committed = static_cast<ReferenceReceipts::Header*>(map)->committed;
  uint64_t first_short = 0;
  std::barrier start(kWriters + 1);
  std::barrier posted(kWriters + 1);
  std::array<std::jthread, kWriters> writers;
  for (auto& writer : writers) {
    writer = std::jthread([&] {
      for (uint64_t round = 1; round <= kRounds; ++round) {
        start.arrive_and_wait();
        if (!receipts.Post(R"({"event":"pcm"})")) std::abort();
        posted.arrive_and_wait();
      }
    });
  }
  for (uint64_t round = 1; round <= kRounds; ++round) {
    start.arrive_and_wait();
    posted.arrive_and_wait();
    // No later Post can rescue this prefix before the reader checks it.
    if (std::atomic_ref<uint64_t>(committed).load(std::memory_order_acquire) != round * kWriters && !first_short)
      first_short = round;
  }
  for (auto& writer : writers) writer.join();
  munmap(map, sizeof(ReferenceReceipts::Header));
  if (first_short) {
    std::fprintf(stderr, "FAIL: incomplete live receipt prefix after all posts in round %llu\n",
                 static_cast<unsigned long long>(first_short));
    return false;
  }
  return receipts.Seal();
}
}  // namespace

int main() {
  const char* tmp = std::getenv("TMPDIR");
  if (!tmp) return 2;
  auto scratch = (std::filesystem::path(tmp) / "test-receipt-publication-XXXXXX").string();
  if (!mkdtemp(scratch.data())) return 2;
  const std::filesystem::path directory(scratch);
  const bool allocation = CheckRetryAfterFailure(
      directory / "allocation.bin", OpenFailure::kAllocation, ENOSPC);
  const bool mapping = CheckRetryAfterFailure(
      directory / "mapping.bin", OpenFailure::kMapping, ENOMEM);
  const bool existing = CheckExistingFile(directory / "existing.bin");
  const bool complete = CheckConcurrentPrefix(directory / "concurrent.bin");
  bool named = true;
  for (int error : {EOPNOTSUPP, EISDIR, EINVAL}) {
    Fallback scenario;
    scenario.tmpfile_error = error;
    named &= CheckFallback(directory / ("tmpfile-" + std::to_string(error)),
                           scenario, OpenFailure::kNone, 0);
  }
  for (int error : {ENOENT, EACCES, EXDEV, EOPNOTSUPP}) {
    Fallback scenario;
    scenario.proc_link_error = error;
    named &= CheckFallback(directory / ("proc-link-" + std::to_string(error)),
                           scenario, OpenFailure::kNone, 0);
  }
  Fallback scenario;
  scenario.tmpfile_error = EOPNOTSUPP;
  named &= CheckFallback(directory / "named-allocation", scenario,
                         OpenFailure::kAllocation, ENOSPC);
  named &= CheckFallback(directory / "named-mapping", scenario,
                         OpenFailure::kMapping, ENOMEM);
  named &= CheckFallback(directory / "named-existing", scenario,
                         OpenFailure::kNone, EEXIST);
  scenario.replace_paths = true;
  named &= CheckFallback(directory / "named-allocation-replaced", scenario,
                         OpenFailure::kAllocation, ENOSPC);
  named &= CheckFallback(directory / "named-mapping-replaced", scenario,
                         OpenFailure::kMapping, ENOMEM);
  std::filesystem::remove_all(directory);
  if (!allocation || !mapping || !existing || !complete || !named) return 1;
  std::puts("PASS: post-create failures clean up for retry; EEXIST preserves the file");
  std::puts("PASS: each group of completed posts advances the live prefix without another writer");
}
