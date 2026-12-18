// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/reference_receipts.h"

#include <array>
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>

namespace {
enum class OpenFailure { kNone, kAllocation, kMapping };
OpenFailure open_failure = OpenFailure::kNone;
std::filesystem::path opening_path;
bool published_while_opening = false;

void ObserveReceiptPath() {
  published_while_opening |=
      !opening_path.empty() && std::filesystem::exists(opening_path);
}
}  // namespace

// The standalone fixture links with --wrap=posix_fallocate,--wrap=mmap.
extern "C" int __real_posix_fallocate(int fd, off_t offset, off_t length);
extern "C" int __wrap_posix_fallocate(int fd, off_t offset, off_t length) {
  ObserveReceiptPath();
  if (open_failure == OpenFailure::kAllocation) return ENOSPC;
  return __real_posix_fallocate(fd, offset, length);
}

extern "C" void* __real_mmap(void* address, size_t length, int prot,
                             int flags, int fd, off_t offset);
extern "C" void* __wrap_mmap(void* address, size_t length, int prot,
                             int flags, int fd, off_t offset) {
  ObserveReceiptPath();
  if (open_failure == OpenFailure::kMapping) {
    errno = ENOMEM;
    return MAP_FAILED;
  }
  return __real_mmap(address, length, prot, flags, fd, offset);
}

namespace {
  using alloy::reference::ReferenceReceipts;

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

bool CheckExistingFile(const std::filesystem::path& path) {
  std::ofstream(path) << "existing receipt\n";
  ReferenceReceipts receipts;
  const bool opened = receipts.Open(path.c_str(), 1);
  const int error = errno;
  std::ifstream input(path);
  std::string content;
  if (!opened && error == EEXIST &&
      std::getline(input, content) && content == "existing receipt" &&
      input.peek() == std::char_traits<char>::eof()) {
    return true;
  }
  std::fputs("FAIL: exclusive open did not preserve the existing receipt\n", stderr);
  return false;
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
  std::filesystem::remove_all(directory);
  if (!allocation || !mapping || !existing || !complete) return 1;
  std::puts("PASS: post-create failures clean up for retry; EEXIST preserves the file");
  std::puts("PASS: each group of completed posts advances the live prefix without another writer");
}
