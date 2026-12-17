// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_RECEIPTS_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_RECEIPTS_H_

#include <atomic>
#include <bit>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string_view>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace alloy::reference {

// Binary layout shared with guest_test_support/media/receipts.py. Slots are
// never recycled. Writers publish their slot, then advance the contiguous
// commit index as far as they can without waiting for a preempted producer.
class ReferenceReceipts {
 public:
  enum class Failure : uint64_t { kNone, kCapacity, kOversize, kIncomplete };
  static constexpr uint64_t kMagic = 0x3154504352594c41;  // ALYRCPT1
  struct Header {
    uint64_t magic, capacity, reserved, committed, sealed, failure, unused[2];
  };
  struct Record {
    uint64_t published;
    uint32_t size, checksum;
    char payload[1008];
  };
  static_assert(sizeof(Header) == 64 && sizeof(Record) == 1024);
  static_assert(std::endian::native == std::endian::little);
  static_assert(std::atomic_ref<uint64_t>::is_always_lock_free);

  ReferenceReceipts() = default;
  ReferenceReceipts(const ReferenceReceipts&) = delete;
  ReferenceReceipts& operator=(const ReferenceReceipts&) = delete;
  ~ReferenceReceipts() { if (header_) munmap(header_, bytes_); }

  bool Open(const char* path, uint64_t capacity) {
    if (!capacity || capacity > (std::numeric_limits<off_t>::max() - sizeof(Header)) / sizeof(Record)) {
      errno = EINVAL;
      return false;
    }
    const int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    const size_t bytes = sizeof(Header) + capacity * sizeof(Record);
    const int error = posix_fallocate(fd, 0, bytes);
    void* map = error ? MAP_FAILED : mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    const int saved = error ? error : errno;
    close(fd);
    if (map == MAP_FAILED) {
      // Only this path follows a successful exclusive create.
      unlink(path);
      errno = saved;
      return false;
    }
    bytes_ = bytes;
    header_ = static_cast<Header*>(map);
    records_ = reinterpret_cast<Record*>(header_ + 1);
    header_->capacity = capacity;
    Atomic(header_->magic).store(kMagic, std::memory_order_release);
    return true;
  }

  bool Post(std::string_view payload) {
    if (failure() != Failure::kNone) return false;
    if (payload.empty() || payload.size() > sizeof(Record::payload)) {
      Fail(Failure::kOversize);
      return false;
    }
    const auto slot = Atomic(header_->reserved).fetch_add(1, std::memory_order_relaxed);
    if (slot >= header_->capacity) {
      Fail(Failure::kCapacity);
      return false;
    }
    auto& entry = records_[slot];
    std::memcpy(entry.payload, payload.data(), payload.size());
    entry.size = payload.size();
    entry.checksum = Checksum(payload);
    // Publication and scans share one order. Without it, two producers can
    // both miss the other's slot and leave a permanent hole in the live prefix
    // until another producer arrives, even though both posts completed.
    Atomic(entry.published).store(slot + 1, std::memory_order_seq_cst);
    Advance();
    return true;
  }

  Failure failure() const {
    return static_cast<Failure>(Atomic(header_->failure).load(std::memory_order_acquire));
  }

  static const char* Reason(Failure failure) {
    switch (failure) {
      case Failure::kNone: return "";
      case Failure::kCapacity: return "receipt capacity exhausted";
      case Failure::kOversize: return "grading receipt exceeds record size";
      case Failure::kIncomplete: return "grading receipt commit index incomplete";
    }
    return "unknown grading receipt failure";
  }

  // Called only after all producer threads have retired. The sealed count is
  // independently checked against reserved, committed, and each record index.
  bool Seal() {
    if (failure() != Failure::kNone) return false;
    const auto committed = Atomic(header_->committed).load(std::memory_order_acquire);
    if (committed != header_->reserved) {
      Fail(Failure::kIncomplete);
      return false;
    }
    Atomic(header_->sealed).store(committed + 1, std::memory_order_release);
    return true;
  }

 private:
  static std::atomic_ref<uint64_t> Atomic(uint64_t& field) { return std::atomic_ref<uint64_t>(field); }

  static uint32_t Checksum(std::string_view bytes) {
    // Adler-32 for torn/corrupt records, not authenticity. A record is short
    // enough that both sums fit uint32_t without reducing within the loop.
    uint32_t a = 1, b = 0;
    for (unsigned char c : bytes) { a += c; b += a; }
    return ((b % 65521) << 16) | (a % 65521);
  }

  void Fail(Failure failure) {
    uint64_t none = 0;
    Atomic(header_->failure).compare_exchange_strong(none, static_cast<uint64_t>(failure),
                                                      std::memory_order_release);
  }

  void Advance() {
    auto committed = Atomic(header_->committed);
    auto next = committed.load(std::memory_order_acquire);
    // Acquire each slot before publishing it via the shared commit index.
    while (next < header_->capacity &&
           Atomic(records_[next].published).load(std::memory_order_seq_cst) == next + 1) {
      if (committed.compare_exchange_weak(next, next + 1, std::memory_order_acq_rel)) ++next;
    }
  }

  size_t bytes_ = 0;
  Header* header_ = nullptr;
  Record* records_ = nullptr;
};

}  // namespace alloy::reference
#endif
