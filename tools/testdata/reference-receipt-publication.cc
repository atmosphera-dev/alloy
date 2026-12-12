// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/reference_receipts.h"

#include <array>
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <thread>

namespace {
using alloy::reference::ReferenceReceipts;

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
  const auto path = std::filesystem::path(scratch) / "concurrent.bin";
  const bool complete = CheckConcurrentPrefix(path);
  std::filesystem::remove(path);
  std::filesystem::remove(scratch);
  if (!complete) return 1;
  std::puts("PASS: each group of completed posts advances the live prefix without another writer");
}
