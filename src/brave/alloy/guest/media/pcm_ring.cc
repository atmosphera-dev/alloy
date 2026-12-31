// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/pcm_ring.h"
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <sys/mman.h>
#include <unistd.h>
#include "brave/alloy/guest/session/extensions.h"
namespace alloy::guest::media {
bool PcmBytes(int channels, int frames, size_t* bytes) {
  if (channels <= 0 || frames <= 0 ||
      static_cast<size_t>(frames) > std::numeric_limits<size_t>::max() / sizeof(float) / channels)
    return false;
  *bytes = static_cast<size_t>(frames) * channels * sizeof(float);
  return *bytes <= static_cast<uint64_t>(std::numeric_limits<off_t>::max());
}
bool PackPcm(const PcmInfo& p, std::string* out) {
  return PackFields({std::to_string(p.token), std::to_string(p.generation),
      std::to_string(p.sequence), std::to_string(p.first_sample),
      std::to_string(p.dropped_frames), std::to_string(p.time_us),
      std::to_string(p.source_us), std::to_string(p.gap_us), std::to_string(p.rate),
      std::to_string(p.channels), std::to_string(p.layout), std::to_string(p.frames),
      std::to_string(p.bytes), "f32le-planar"}, out);
}
bool UnpackPcm(Owner owner, const std::string& text, PcmInfo* out) {
  std::vector<std::string> f;
  uint64_t n[13] = {};
  int64_t source = 0;
  if (!UnpackFields(text, 14, &f) || f[13] != "f32le-planar" ||
      !ParseSigned(f[6], &source)) return false;
  for (size_t i = 0; i < 13; ++i)
    if (i != 6 && !ParseUnsigned(f[i], &n[i])) return false;
  if (!n[0] || !n[1] || !n[2]) return false;
  for (size_t i = 8; i <= 11; ++i)
    if (n[i] > std::numeric_limits<int>::max()) return false;
  size_t bytes = 0;
  if (!n[8] || !PcmBytes(n[9], n[11], &bytes) || bytes != n[12]) return false;
  *out = {owner, n[0], n[1], n[2], n[3], n[4], n[5], source, n[7],
          static_cast<int>(n[8]), static_cast<int>(n[9]), static_cast<int>(n[10]),
          static_cast<int>(n[11]), bytes};
  return true;
}
struct PcmRing::Slot {
  enum State { kFree, kWriting, kReady, kLeased };
  std::atomic<State> state{kFree};
  base::ScopedFD fd;
  void* mapping = MAP_FAILED;
  size_t bytes = 0;
  PcmInfo info;
  ~Slot() { if (mapping != MAP_FAILED) munmap(mapping, bytes); }
};
PcmRing::PcmRing() = default;
PcmRing::~PcmRing() = default;
bool PcmRing::Configure(uint32_t count, uint64_t budget, int rate, int layout,
                         int channels, int max_frames) {
  size_t bytes = 0;
  if (retired_ || !slots_.empty() || !count || rate <= 0 || layout < 0 ||
      !PcmBytes(channels, max_frames, &bytes) || count > budget / bytes) return false;
  std::vector<std::unique_ptr<Slot>> slots;
  for (uint32_t i = 0; i < count; ++i) {
    auto slot = std::make_unique<Slot>();
    slot->bytes = bytes;
    slot->fd.reset(memfd_create("alloy-pcm", MFD_CLOEXEC | MFD_ALLOW_SEALING));
    if (!slot->fd.is_valid() || ftruncate(slot->fd.get(), bytes)) return false;
    slot->mapping = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, slot->fd.get(), 0);
    if (slot->mapping == MAP_FAILED || fcntl(slot->fd.get(), F_ADD_SEALS,
        F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE | F_SEAL_SEAL)) return false;
    slots.push_back(std::move(slot));
  }
  slots_ = std::move(slots);
  ready_.resize(slots_.size() + 1);
  rate_ = rate; layout_ = layout; channels_ = channels; max_frames_ = max_frames;
  return true;
}
void PcmRing::Continue(uint64_t capture, const PcmPosition& after) {
  capture_ = capture;
  sequence_ = after.sequence;
  generation_ = after.generation;
  dropped_.store(after.dropped_frames);
  owner_ = {};  // The first packet starts a source epoch.
}
bool PcmRing::Leased() const {
  for (const auto& slot : slots_)
    if (slot->state.load(std::memory_order_acquire) == Slot::kLeased) return true;
  return false;
}
void PcmRing::Gap(uint64_t frames) {
  uint64_t old = dropped_.load();
  for (;;) {
    if (frames > std::numeric_limits<uint64_t>::max() - old) { Retire(); return; }
    if (dropped_.compare_exchange_weak(old, old + frames)) return;
  }
}
bool PcmRing::Capture(Owner owner, const float* const* input, int frames,
                      uint64_t time, int64_t source, uint64_t gap, bool restart) {
  if (retired_ || slots_.empty() || frames <= 0) return false;
  if (owner != owner_ || restart || !generation_) {
    if (generation_ == std::numeric_limits<uint64_t>::max()) { Retire(); return false; }
    ++generation_; cursor_ = 0; owner_ = owner;
  }
  const __uint128_t wide_gap = (static_cast<__uint128_t>(gap) * rate_) / 1000000;
  if (wide_gap > std::numeric_limits<uint64_t>::max()) { Retire(); return false; }
  const uint64_t gap_frames = static_cast<uint64_t>(wide_gap);
  if (gap_frames > std::numeric_limits<uint64_t>::max() - cursor_ ||
      static_cast<uint64_t>(frames) > std::numeric_limits<uint64_t>::max() - cursor_ - gap_frames ||
      sequence_ == kPcmMaxPacket) { Retire(); return false; }
  cursor_ += gap_frames;
  Gap(gap_frames);
  if (retired_) return false;
  const uint64_t first = cursor_;
  cursor_ += frames;
  ++sequence_;
  bool valid = input && frames <= max_frames_;
  for (int c = 0; valid && c < channels_; ++c) valid = input[c] != nullptr;
  if (!valid) { Gap(frames); return false; }
  for (const auto& slot : slots_) {
    auto expected = Slot::kFree;
    if (!slot->state.compare_exchange_strong(expected, Slot::kWriting,
          std::memory_order_acquire)) continue;
    // Pack short packets tightly. Bytes beyond the described extent are not
    // exposed through the public packet's bounded copy interface.
    for (int c = 0; c < channels_; ++c)
      memcpy(static_cast<float*>(slot->mapping) + static_cast<size_t>(c) * frames,
               input[c], static_cast<size_t>(frames) * sizeof(float));
    size_t bytes = 0;
    PcmBytes(channels_, frames, &bytes);
    slot->info = {owner, capture_ << kPcmPacketBits | sequence_, generation_, sequence_, first, dropped_.load(),
                  time, source, gap, rate_, channels_, layout_, frames, bytes};
    slot->state.store(Slot::kReady, std::memory_order_release);
    const size_t tail = published_.load(std::memory_order_relaxed);
    ready_[tail] = slot.get();
    published_.store((tail + 1) % ready_.size(), std::memory_order_release);
    return true;
  }
  Gap(frames);
  return false;
}
std::optional<PcmInfo> PcmRing::Take() {
  return Take(nullptr);
}
std::optional<PcmInfo> PcmRing::TakeForTest(const std::function<void()>& observed) {
  return Take(&observed);
}
std::optional<PcmInfo> PcmRing::Take(const std::function<void()>* observed) {
  const size_t head = read_.load(std::memory_order_relaxed);
  const size_t tail = published_.load(std::memory_order_acquire);
  if (observed) (*observed)();
  if (head == tail) return std::nullopt;
  Slot* next = ready_[head];
  next->state.store(Slot::kLeased, std::memory_order_release);
  read_.store((head + 1) % ready_.size(), std::memory_order_relaxed);
  return next->info;
}
bool PcmRing::Ready() const {
  return read_.load(std::memory_order_relaxed) != published_.load(std::memory_order_acquire);
}
int PcmRing::Handle(uint64_t token) const {
  for (const auto& slot : slots_)
    if (slot->state.load(std::memory_order_acquire) == Slot::kLeased && slot->info.token == token)
      return slot->fd.get();
  return -1;
}
bool PcmRing::Release(Owner owner, uint64_t token) {
  for (const auto& slot : slots_)
    if (slot->state.load(std::memory_order_acquire) == Slot::kLeased &&
        slot->info.owner == owner && slot->info.token == token) {
      slot->state.store(Slot::kFree, std::memory_order_release);
      return true;
    }
  return false;
}
void PcmRing::Retire() { retired_.store(true); }
}  // namespace alloy::guest::media
