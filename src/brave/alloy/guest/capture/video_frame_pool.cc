// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/video_frame_pool.h"

#include <algorithm>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>

#include "base/compiler_specific.h"
#include "base/numerics/checked_math.h"
#include "base/posix/eintr_wrapper.h"
#include "media/base/video_frame.h"

namespace alloy::capture {
namespace {

media::VideoPixelFormat ChromiumPixelFormat(VideoPixelFormat format) {
  switch (format) {
    case VideoPixelFormat::kArgb8888:
      return media::PIXEL_FORMAT_ARGB;
    case VideoPixelFormat::kNv12:
      return media::PIXEL_FORMAT_NV12;
    case VideoPixelFormat::kYuy2:
      return media::PIXEL_FORMAT_YUY2;
  }
  return media::PIXEL_FORMAT_UNKNOWN;
}

}  // namespace

struct VideoFramePool::Slot {
  enum class State { kFree, kAcquired, kSubmitted, kInvalid };

  explicit Slot(size_t size) : size(size) {}
  ~Slot() {
    if (mapping != MAP_FAILED) {
      munmap(mapping, size);
    }
  }

  bool Allocate() {
    fd.reset(memfd_create("alloy-capture-frame", MFD_CLOEXEC | MFD_ALLOW_SEALING));
    if (!fd.is_valid() || ftruncate(fd.get(), size) != 0) {
      return false;
    }
    mapping = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0);
    // Keep the original app mapping writable for slot reuse. Consumers cannot
    // resize a slot, write through its FD, or make a new writable mapping.
    return mapping != MAP_FAILED &&
           fcntl(fd.get(), F_ADD_SEALS,
                 F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE |
                     F_SEAL_SEAL) == 0;
  }

  base::span<uint8_t> Bytes() const {
    // SAFETY: Allocate mapped `size` bytes, and the extent is sealed until
    // this slot unmaps it at destruction.
    return UNSAFE_BUFFERS(base::span(static_cast<uint8_t*>(mapping), size));
  }

  const size_t size;
  base::ScopedFD fd;
  void* mapping = MAP_FAILED;
  State state = State::kFree;
  VideoFrameLayout layout;
  VideoFrameFormat format{};
  uint64_t token = 0;
  unsigned written_planes = 0;
  // A mute came while the app held this frame, so it is never delivered.
  bool withheld = false;
};

VideoFramePool::VideoFramePool(guest::Owner owner,
                               std::vector<VideoFrameFormat> formats,
                               bool any_format)
    : owner_(owner), formats_(std::move(formats)), any_format_(any_format) {}
VideoFramePool::~VideoFramePool() = default;

std::optional<VideoFrameLayout> VideoFrameLayout::ForFormat(
    VideoFrameFormat format) {
  const auto pixel_format = ChromiumPixelFormat(format.pixel_format);
  if (pixel_format == media::PIXEL_FORMAT_UNKNOWN || format.width <= 0 ||
      format.height <= 0 ||
      !media::VideoFrame::IsValidCodedSize(gfx::Size(format.width, format.height))) {
    return std::nullopt;
  }
  VideoFrameLayout layout;
  layout.plane_count = media::VideoFrame::NumPlanes(pixel_format);
  for (size_t i = 0; i < layout.plane_count; ++i) {
    const size_t stride =
        media::VideoFrame::RowBytes(i, pixel_format, format.width);
    const size_t rows = media::VideoFrame::Rows(i, pixel_format, format.height);
    size_t end;
    if (!(base::CheckMul(stride, rows) + layout.bytes).AssignIfValid(&end) ||
        !base::IsValueInRangeForNumericType<off_t>(end)) {
      return std::nullopt;
    }
    layout.planes[i] = {layout.bytes, stride, rows};
    layout.bytes = end;
  }
  return layout;
}

std::unique_ptr<VideoFramePool> VideoFramePool::Create(
    guest::Owner owner,
    size_t capacity,
    base::span<const VideoFrameFormat> formats) {
  if (capacity < 2 || capacity > 8 || formats.empty() || !owner.view ||
      !owner.document || !owner.request || !owner.generation) {
    return nullptr;
  }
  size_t extent = 0;
  for (auto format : formats) {
    auto layout = VideoFrameLayout::ForFormat(format);
    if (!layout) {
      return nullptr;
    }
    extent = std::max(extent, layout->bytes);
  }
  auto pool = std::unique_ptr<VideoFramePool>(new VideoFramePool(
      owner, std::vector<VideoFrameFormat>(formats.begin(), formats.end()),
      /*any_format=*/false));
  for (size_t i = 0; i < capacity; ++i) {
    auto slot = std::make_unique<Slot>(extent);
    if (!slot->Allocate()) {
      return nullptr;
    }
    pool->slots_.push_back(std::move(slot));
  }
  return pool;
}

std::unique_ptr<VideoFramePool> VideoFramePool::CreateForDisplay(
    guest::Owner owner,
    size_t capacity) {
  if (capacity < 2 || capacity > 8 || !owner.view || !owner.document ||
      !owner.request || !owner.generation) {
    return nullptr;
  }
  auto pool = std::unique_ptr<VideoFramePool>(
      new VideoFramePool(owner, {}, /*any_format=*/true));
  for (size_t i = 0; i < capacity; ++i) {
    // Sized by the first frame that uses the slot.
    pool->slots_.push_back(std::make_unique<Slot>(0));
  }
  return pool;
}

std::optional<VideoFrameSlot> VideoFramePool::Acquire(VideoFrameFormat format) {
  if (ended_ || !next_token_) {
    return std::nullopt;
  }
  const auto layout = VideoFrameLayout::ForFormat(format);
  if (!layout || (!any_format_ && !std::ranges::contains(formats_, format))) {
    return std::nullopt;
  }
  // Prefer an existing free slot that already fits before growing a smaller
  // one, so an allocation failure (e.g. EMFILE) cannot drop a frame when a
  // reusable slot already exists.
  std::optional<size_t> chosen;
  for (size_t i = 0; i < slots_.size(); ++i) {
    if (slots_[i]->state != Slot::State::kFree) {
      continue;
    }
    if (slots_[i]->size >= layout->bytes) {
      chosen = i;
      break;
    }
    if (!chosen) {
      chosen = i;
    }
  }
  if (!chosen) {
    ++dropped_;
    return std::nullopt;
  }
  const size_t i = *chosen;
  if (slots_[i]->size < layout->bytes) {
    // A sealed slot can't grow; a consumer never holds a free slot, so a
    // fresh one replaces it.
    auto grown = std::make_unique<Slot>(layout->bytes);
    if (!grown->Allocate()) {
      ++dropped_;
      return std::nullopt;
    }
    slots_[i] = std::move(grown);
  }
  auto& slot = *slots_[i];
  slot.layout = *layout;
  slot.format = format;
  slot.written_planes = 0;
  slot.withheld = false;
  slot.token = next_token_++;
  slot.state = Slot::State::kAcquired;
  return VideoFrameSlot{{owner_, slot.token, i}, format};
}

const VideoFramePool::Slot* VideoFramePool::Find(VideoFrameCredit credit) const {
  if (credit.owner != owner_ || !credit.token || credit.slot >= slots_.size()) {
    return nullptr;
  }
  const auto& slot = *slots_[credit.slot];
  return slot.state != Slot::State::kFree && slot.token == credit.token ? &slot
                                                                      : nullptr;
}

VideoFramePool::Slot* VideoFramePool::Find(VideoFrameCredit credit) {
  return const_cast<Slot*>(std::as_const(*this).Find(credit));
}

bool VideoFramePool::WritePlane(VideoFrameCredit credit,
                                 size_t plane,
                                 base::span<const uint8_t> src,
                                 size_t src_stride,
                                 size_t row_bytes,
                                 size_t rows) {
  auto* slot = Find(credit);
  if (ended_ || !slot || slot->state != Slot::State::kAcquired ||
      plane >= slot->layout.plane_count) {
    return false;
  }
  const auto& dst = slot->layout.planes[plane];
  size_t src_bytes;
  if (row_bytes != dst.stride || rows != dst.rows || src_stride < row_bytes ||
      !(base::CheckMul(src_stride, rows - 1) + row_bytes)
           .AssignIfValid(&src_bytes) ||
      src.size() < src_bytes) {
    return false;
  }
  slot->withheld |= muted_;
  if (!slot->withheld) {
    auto storage = slot->Bytes();
    for (size_t row = 0; row < rows; ++row) {
      storage.subspan(dst.offset + row * dst.stride, row_bytes)
          .copy_from(src.subspan(row * src_stride, row_bytes));
    }
  }
  slot->written_planes |= 1u << plane;
  return true;
}

VideoFramePool::SubmitResult VideoFramePool::Submit(VideoFrameCredit credit) {
  if (ended_) {
    return SubmitResult::kEnded;
  }
  auto* slot = Find(credit);
  if (!slot || slot->state != Slot::State::kAcquired) {
    return SubmitResult::kInvalid;
  }
  if (slot->written_planes != (1u << slot->layout.plane_count) - 1) {
    slot->state = Slot::State::kInvalid;
    ++dropped_;
    return SubmitResult::kInvalid;
  }
  if (muted_ || slot->withheld) {
    slot->state = Slot::State::kFree;
    ++dropped_;
  } else {
    slot->state = Slot::State::kSubmitted;
  }
  return SubmitResult::kAccepted;
}

bool VideoFramePool::SetMuted(bool muted) {
  if (ended_ || muted_ == muted) {
    return false;
  }
  muted_ = muted;
  if (muted_) {
    WithholdHeldFrames();
  }
  return true;
}

void VideoFramePool::WithholdHeldFrames() {
  for (auto& slot : slots_) {
    if (slot->state == Slot::State::kAcquired ||
        slot->state == Slot::State::kInvalid) {
      slot->withheld = true;
      std::ranges::fill(slot->Bytes(), 0);
    }
  }
}

std::optional<VideoFrameFormat> VideoFramePool::FormatOf(
    VideoFrameCredit credit) const {
  const auto* slot = Find(credit);
  return slot ? std::optional(slot->format) : std::nullopt;
}

base::span<const uint8_t> VideoFramePool::Read(VideoFrameCredit credit) const {
  const auto* slot = Find(credit);
  return slot && slot->state == Slot::State::kSubmitted
             ? slot->Bytes().first(slot->layout.bytes)
             : base::span<const uint8_t>();
}

base::ScopedFD VideoFramePool::DuplicateHandle(VideoFrameCredit credit) const {
  const auto* slot = Find(credit);
  return base::ScopedFD(slot && slot->state == Slot::State::kSubmitted
                            ? HANDLE_EINTR(fcntl(slot->fd.get(), F_DUPFD_CLOEXEC, 0))
                            : -1);
}

bool VideoFramePool::Abandon(VideoFrameCredit credit) {
  auto* slot = Find(credit);
  if (!slot || slot->state == Slot::State::kSubmitted) {
    return false;
  }
  slot->state = Slot::State::kFree;
  return true;
}

bool VideoFramePool::Release(VideoFrameCredit credit) {
  auto* slot = Find(credit);
  if (!slot || slot->state != Slot::State::kSubmitted) {
    return false;
  }
  slot->state = Slot::State::kFree;
  return true;
}

void VideoFramePool::Retire() {
  ended_ = true;
}

}  // namespace alloy::capture
