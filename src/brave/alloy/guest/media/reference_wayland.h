// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_WAYLAND_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_WAYLAND_H_
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>
#include <vector>
#include "brave/alloy/guest/media/reference_pixels.h"
#include "brave/alloy/guest/media/reference_player_io.h"
#include "brave/alloy/guest/media/reference_window_geometry.h"
namespace alloy::reference {
class ClipboardRequests;
struct WindowGpuPicture {
  struct Plane { int fd = -1; uint32_t stride = 0, offset = 0; };
  std::vector<Plane> planes;
  uint32_t format = 0;
  uint64_t modifier = 0;
  int acquire_fence = -1;
  // The callback owns a separate public lease and registers the actual
  // compositor-read completion fence before that reference is released.
  std::function<bool(int)> release;
  ~WindowGpuPicture() {
    for (const auto& plane : planes) if (plane.fd >= 0) close(plane.fd);
    if (acquire_fence >= 0) close(acquire_fence);
  }
};
class WindowGpuRetirements {
 public:
  template <typename Register>
  void RetireImportedGpu(std::shared_ptr<const WindowGpuPicture>& gpu, const Register& register_fences) {
    if (register_fences()) gpu.reset();
    else failed_.push_back(std::move(gpu));
  }
  // Called only after the SDK's OnClosed barrier and after the renderer joins.
  // The producer already retired these credits; this is not GPU completion.
  void OnSessionClosed() { failed_.clear(); }
 private:
  std::vector<std::shared_ptr<const WindowGpuPicture>> failed_;
};
// App-only native display consumer. No guest, audio or recorder ownership.
struct WindowPicture {
  std::optional<WindowGeometry> geometry;
  std::shared_ptr<const PixelStorage> pixels;
  std::shared_ptr<const WindowGpuPicture> gpu;
  int width = 0, height = 0;
  size_t stride = 0;
  uint64_t reference_us = 0, ready_app_us = 0;
  uint64_t document = 0, generation = 0, clock_generation = 0;
  uint64_t acquire_ready_app_us = 0;
  uint64_t selected_app_us = 0, selected_reference_us = 0;
  uint64_t next_due_app_us = 0;
  uint64_t reference_app_us = 0;
  std::shared_ptr<std::atomic<uint64_t>> click_marker;
  std::string fields;
  std::function<std::string()> identity_fields;
  std::string Fields() const { return fields + (identity_fields ? identity_fields() : ""); }
};
enum class BufferBacking { kEmpty, kShm, kGpu };

struct WaylandBufferStorage {
  BufferBacking backing = BufferBacking::kEmpty;
  void* data = MAP_FAILED;
  int width = 0, height = 0;
  bool busy = false;
  std::shared_ptr<const PixelStorage> source;
  std::shared_ptr<const WindowGpuPicture> gpu;

  bool IsShm(int buffer_width, int buffer_height) const {
    return backing == BufferBacking::kShm && !gpu && data &&
        data != MAP_FAILED && width == buffer_width && height == buffer_height;
  }
  uint8_t* ShmPixels(int buffer_width, int buffer_height) const {
    return IsShm(buffer_width, buffer_height) ? static_cast<uint8_t*>(data)
                                             : nullptr;
  }
  bool MatchesShmSource(const WindowPicture& picture,
                        int buffer_width, int buffer_height) const {
    return !busy && !picture.gpu && picture.pixels &&
        IsShm(buffer_width, buffer_height) && source == picture.pixels;
  }
};
struct WindowPresentation {
  uint64_t commit = 0, app_us = 0, raw_ns = 0;
  uint32_t refresh_ns = 0, flags = 0;
  uint64_t sequence = 0, mapping_uncertainty_us = 0;
  uint64_t acquired_app_us = 0, submitted_app_us = 0, latched_app_us = 0;
  uint64_t output_epoch = 0;
  bool source_update = false, stable = false;
};
inline bool CanSubmitWindowPicture(bool pacing_pending, bool source_latch_pending,
                                   bool configured, const WindowPicture* picture,
                                   bool source_changed, bool released_buffer) {
  return !source_latch_pending && configured && picture &&
      (!pacing_pending || (source_changed && released_buffer));
}
// References are the displayed view, not the compositor's window geometry.
struct WindowInput {
  enum Kind { kMove, kEnter, kLeave, kButton, kWheel, kFocus, kKeymap, kKey,
              kModifiers, kRepeatInfo, kRepeatTick, kCaptureLost };
  Kind kind;
  uint64_t document = 0, generation = 0, captured = 0;
  double x = 0, y = 0;
  struct Axis {
    double dip = 0;
    bool has120 = false;
    int32_t value120 = 0;
    bool stop = false;
  };
  Axis horizontal, vertical;
  int axis_source = 4, repeat_rate = 0, repeat_delay = 0;
  uint32_t code = 0, state = 0, latched = 0, locked = 0, group = 0;
  int fd = -1;
};
struct ClickReceipt {
  uint64_t ordinal = 0;
  uint64_t dispatch_app_us = 0;
};
// Accessed under the SDK consumer's mutex. The HUD measures only the newest
// click, and receipt delivery need not wait for the input call to return.
class InteractiveClickReceipts {
 public:
  void Accepted(uint64_t id, uint64_t document, uint64_t dispatch_app_us) {
    if (document_ != document) { document_ = document; ordinal_ = 0; }
    ++ordinal_;
    id_ = id;
    dispatch_app_us_ = dispatch_app_us;
  }
  ClickReceipt Lookup(uint64_t id, uint64_t document) const {
    if (id != id_ || document != document_) return {};
    return {ordinal_, dispatch_app_us_};
  }
 private:
  uint64_t document_ = 0, ordinal_ = 0;
  uint64_t id_ = 0, dispatch_app_us_ = 0;
};
struct InteractiveWindow {
  bool local_page = false;
  std::shared_ptr<ClipboardRequests> clipboard;
  std::function<uint64_t(const WindowInput&)> input;
  std::function<uint64_t()> repeat_deadline;
  std::function<ClickReceipt(uint64_t, uint64_t)> click_receipt;
  std::function<void(void*, int, int, const std::string&)> draw;
  std::atomic<uint64_t> inspect_until{0};
};
class WaylandWindow {
 public:
  using Clock = std::function<uint64_t()>;
  using Report = std::function<void(std::string, std::string)>;
  using Select = std::function<std::shared_ptr<const WindowPicture>(uint64_t presentation_target_app_us)>;
  using Presented = std::function<void(const WindowPicture&, const WindowPresentation&)>;
  using Resize = std::function<bool(WindowGeometry)>;
  explicit WaylandWindow(WindowGpuRetirements* failed_gpu = nullptr);
  ~WaylandWindow();
  void Wake();
  // Only after Run has returned and its thread has joined.
  bool WriteLog();
  // |directory| takes the log and has to outlive this window.
  bool Run(const OutputDirectory& directory, Clock clock, Select select, Presented presented,
           Report report, std::function<bool()> stop, std::function<void()> timing_reset = {},
           std::shared_ptr<InteractiveWindow> interactive = {}, Resize resize = {});
 private:
  class State;
  std::unique_ptr<State> state_;
};
}  // namespace alloy::reference
#endif
