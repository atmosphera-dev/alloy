// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/reference_wayland.h"
#include "brave/alloy/guest/media/reference_timeline.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include "presentation-time-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "linux-dmabuf-unstable-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
namespace alloy::reference {
WindowGpuPicture::~WindowGpuPicture() {
  for (const auto& plane : planes) if (plane.fd >= 0) close(plane.fd);
  if (acquire_fence >= 0) close(acquire_fence);
}
class WaylandWindow::State {
 public:
  State() : wake_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {}
  void Wake() const {
    const uint64_t value = 1;
    if (wake_ >= 0) { const auto ignored = write(wake_, &value, sizeof(value)); (void)ignored; }
  }
  ~State() {
    for (auto& [proxy, pending] : feedback_) wp_presentation_feedback_destroy(proxy);
    if (callback_) wl_callback_destroy(callback_);
    if (source_callback_) wl_callback_destroy(source_callback_);
    for (auto& slot : buffers_) Free(*slot);
    if (viewport_) wp_viewport_destroy(viewport_);
    if (viewporter_) wp_viewporter_destroy(viewporter_);
    if (dmabuf_) zwp_linux_dmabuf_v1_destroy(dmabuf_);
    if (toplevel_) xdg_toplevel_destroy(toplevel_);
    if (shell_surface_) xdg_surface_destroy(shell_surface_);
    if (surface_) wl_surface_destroy(surface_);
    for (auto& [id, output] : outputs_) wl_output_destroy(output->proxy);
    if (shell_) xdg_wm_base_destroy(shell_);
    if (presentation_) wp_presentation_destroy(presentation_);
    if (shm_) wl_shm_destroy(shm_);
    if (compositor_) wl_compositor_destroy(compositor_);
    if (registry_) wl_registry_destroy(registry_);
    if (display_) wl_display_disconnect(display_);
    if (wake_ >= 0) close(wake_);
  }
  bool Run(const std::string& root, Clock clock, Select select, Presented presented,
           Report report, std::function<bool()> stop, std::function<void()> timing_reset) {
    clock_ = std::move(clock); report_ = std::move(report); presented_ = std::move(presented);
    timing_reset_ = std::move(timing_reset);
    log_.open(root + "/display.jsonl");
    if (!log_ || wake_ < 0) return false;
    display_ = wl_display_connect(nullptr);
    if (!display_) return false;
    registry_ = wl_display_get_registry(display_);
    static const wl_registry_listener registry_listener{Global, Removed};
    wl_registry_add_listener(registry_, &registry_listener, this);
    // Bounded poll/dispatch also handles initial globals/configure; no blocking
    // roundtrip can strand teardown if the compositor stops responding.
    const uint64_t startup = clock_();
    while (!stop() && !failed_) {
      if (!Pump()) { failed_ = true; break; }
      // Same stopped-output criterion as media/visibility.py, applied by the
      // native output owner. It clears phase only; source/audio/recording run on.
      const auto now = clock_();
      if (!timing_stopped_ && last_feedback_ &&
          (now - last_feedback_ > 250000 || (last_callback_ && now - last_callback_ > 250000))) {
        ResetTiming(); timing_stopped_ = true;
      }
      if (!surface_ && compositor_ && shell_ && shm_ && presentation_ && clock_ready_) {
        surface_ = wl_compositor_create_surface(compositor_);
        static const wl_surface_listener surface_listener = [] {
          wl_surface_listener listener{}; listener.enter = Enter; listener.leave = Leave; return listener;
        }();
        wl_surface_add_listener(surface_, &surface_listener, this);
        shell_surface_ = xdg_wm_base_get_xdg_surface(shell_, surface_);
        static const xdg_surface_listener configure_listener{Configure};
        xdg_surface_add_listener(shell_surface_, &configure_listener, this);
        toplevel_ = xdg_surface_get_toplevel(shell_surface_);
        static const xdg_toplevel_listener top_listener{Size, Closed, Bounds, Capabilities};
        xdg_toplevel_add_listener(toplevel_, &top_listener, this);
        xdg_toplevel_set_title(toplevel_, "Alloy M4 - keep this window visible");
        xdg_toplevel_set_app_id(toplevel_, "alloy-m4-reference");
        wl_surface_commit(surface_);
        Emit("window-created", "");
      }
      // Release superseded source references even while callbacks are stopped.
      // A source commit owns its output opportunity until the compositor has
      // latched it. Advancing a mailbox meanwhile can overwrite an otherwise
      // timely picture before the compositor ever samples it.
      auto picture = source_callback_ ? submitted_picture_ :
          (prepared_picture_ ? prepared_picture_ : select(phase_.Target(clock_())));
      next_due_ = picture && !source_callback_ ? picture->next_due_app_us : 0;
      if (picture && picture->gpu && !source_callback_) {
        pollfd fence{picture->gpu->acquire_fence, POLLIN, 0};
        const int ready = poll(&fence, 1, 0);
        if (ready < 0 || (fence.revents & (POLLERR | POLLNVAL))) { failed_ = true; break; }
        if (!ready || !(fence.revents & POLLIN)) { prepared_picture_ = picture; next_due_ = 0; continue; }
        prepared_picture_.reset();
        acquired_ = clock_();
      }
      // A callback requests the next pacing opportunity, not permission to
      // publish source changes. A picture can become due after that callback
      // while the compositor has not latched our earlier commit yet. Keep one
      // callback outstanding, but let the current source update that surface.
      const bool released_buffer = std::any_of(buffers_.begin(), buffers_.end(),
          [](const auto& buffer) { return !buffer->busy; });
      if (!source_callback_ && configured_ && picture && (!callback_ ||
          ((picture->gpu ? picture->gpu != submitted_gpu_ : picture->pixels != submitted_pixels_) &&
           (picture->gpu || released_buffer)))) {
        if (!Submit(std::move(picture))) { failed_ = true; break; }
      }
      if (!configured_ && clock_() - startup > 10000000) {
        Emit("display-error", ",\"reason\":\"Wayland configure or required presentation protocol unavailable\"");
        failed_ = true;
      }
    }
    // Detach before retiring imported leases. A round of server processing
    // releases its buffers; kernel reservation fences then cover GPU readers.
    const auto gpu_busy = [this] {
      return std::any_of(buffers_.begin(), buffers_.end(), [](const auto& b) { return b->gpu && b->busy; });
    };
    if (surface_ && gpu_busy()) {
      wl_surface_attach(surface_, nullptr, 0, 0); wl_surface_commit(surface_); wl_display_flush(display_);
      const auto deadline = clock_() + 10000000;
      while (gpu_busy() && clock_() < deadline) if (!Pump()) { failed_ = true; break; }
      if (gpu_busy()) { Emit("display-error", ",\"reason\":\"GPU buffer release did not complete\""); failed_ = true; }
    }
    // Do not turn unresolved feedback into a fictitious presentation at exit.
    for (auto& [proxy, pending] : feedback_)
      Emit("feedback-pending", Identity(*pending));
    Emit("window-end", ",\"last_callback_app_us\":" + std::to_string(last_callback_));
    return !failed_;
  }
 private:
  struct Buffer {
    State* owner = nullptr;
    wl_buffer* proxy = nullptr;
    void* data = MAP_FAILED;
    size_t bytes = 0;
    int width = 0, height = 0;
    bool busy = false;
    std::shared_ptr<const std::vector<uint8_t>> source;
    std::shared_ptr<const WindowGpuPicture> gpu;
    uint64_t reference = 0;
  };
  struct Output {
    State* owner;
    uint32_t id;
    wl_output* proxy;
    int width = 0, height = 0, refresh = 0, scale = 1;
  };
  struct Pending {
    State* owner;
    uint64_t commit, submitted;
    // Pixels were copied before commit. Feedback retains metadata, not a GPU
    // lease or a buffer that the compositor could still be reading.
    WindowPicture picture;
    uint32_t output = 0;
    bool callback_pending = false;
    bool source_update = false;
    uint64_t acquired = 0, latched = 0, output_epoch = 0;
  };
  static std::string Identity(const Pending& pending) {
    return ",\"commit\":" + std::to_string(pending.commit) +
        ",\"submitted_app_us\":" + std::to_string(pending.submitted) +
        ",\"acquired_app_us\":" + std::to_string(pending.acquired) +
        ",\"latched_app_us\":" + std::to_string(pending.latched) +
        ",\"selected_app_us\":" + std::to_string(pending.picture.selected_app_us) +
        ",\"selected_reference_us\":" + std::to_string(pending.picture.selected_reference_us) +
        ",\"callback_pending\":" + (pending.callback_pending ? "true" : "false") +
        ",\"source_update\":" + (pending.source_update ? "true" : "false") + pending.picture.Fields();
  }
  void Emit(const std::string& event, const std::string& fields) {
    const auto stamped = ",\"app_us\":" + std::to_string(clock_()) + fields;
    log_ << "{\"event\":\"" << event << "\"" << stamped << "}\n";
    log_.flush();
    report_(event, stamped);
  }
  static void Global(void* data, wl_registry* registry, uint32_t id, const char* name, uint32_t version) {
    auto& s = *static_cast<State*>(data);
    if (!strcmp(name, "wl_compositor"))
      s.compositor_ = static_cast<wl_compositor*>(wl_registry_bind(registry, id, &wl_compositor_interface, std::min(version, 4u)));
    else if (!strcmp(name, "wl_shm"))
      s.shm_ = static_cast<wl_shm*>(wl_registry_bind(registry, id, &wl_shm_interface, 1));
    else if (!strcmp(name, "xdg_wm_base")) {
      s.shell_ = static_cast<xdg_wm_base*>(wl_registry_bind(registry, id, &xdg_wm_base_interface, 1));
      static const xdg_wm_base_listener listener{Ping};
      xdg_wm_base_add_listener(s.shell_, &listener, &s);
    } else if (!strcmp(name, "wp_presentation")) {
      s.presentation_ = static_cast<wp_presentation*>(wl_registry_bind(registry, id, &wp_presentation_interface, 1));
      static const wp_presentation_listener listener{ClockId};
      wp_presentation_add_listener(s.presentation_, &listener, &s);
    } else if (!strcmp(name, "zwp_linux_dmabuf_v1") && version >= 3) {
      s.dmabuf_ = static_cast<zwp_linux_dmabuf_v1*>(wl_registry_bind(registry, id, &zwp_linux_dmabuf_v1_interface, 3));
      static const zwp_linux_dmabuf_v1_listener listener{DmaFormat, DmaModifier};
      zwp_linux_dmabuf_v1_add_listener(s.dmabuf_, &listener, &s);
    } else if (!strcmp(name, "wp_viewporter")) {
      s.viewporter_ = static_cast<wp_viewporter*>(wl_registry_bind(registry, id, &wp_viewporter_interface, 1));
    } else if (!strcmp(name, "wl_output")) {
      auto proxy = static_cast<wl_output*>(wl_registry_bind(registry, id, &wl_output_interface, std::min(version, 2u)));
      auto out = std::make_unique<Output>(Output{&s, id, proxy});
      static const wl_output_listener listener = [] {
        wl_output_listener value{}; value.geometry = Geometry; value.mode = Mode;
        value.done = OutputDone; value.scale = Scale; return value;
      }();
      wl_output_add_listener(proxy, &listener, out.get());
      s.outputs_[id] = std::move(out);
    }
  }
  static void DmaFormat(void*, zwp_linux_dmabuf_v1*, uint32_t) {}
  static void DmaModifier(void* data, zwp_linux_dmabuf_v1*, uint32_t format, uint32_t hi, uint32_t lo) {
    static_cast<State*>(data)->formats_.insert({format, (uint64_t(hi) << 32) | lo});
  }
  static void Removed(void* data, wl_registry*, uint32_t id) {
    auto& s = *static_cast<State*>(data);
    auto found = s.outputs_.find(id);
    if (found != s.outputs_.end()) {
      s.ResetTiming();
      s.Emit("output-removed", ",\"output\":" + std::to_string(id));
      wl_output_destroy(found->second->proxy); s.outputs_.erase(found);
    }
  }
  static void Ping(void*, xdg_wm_base* shell, uint32_t serial) { xdg_wm_base_pong(shell, serial); }
  static void ClockId(void* data, wp_presentation*, uint32_t clock) {
    auto& s = *static_cast<State*>(data);
    timespec value{};
    // Both clocks are monotonic; RAW can differ in epoch/rate from Chromium's
    // TimeTicks. Each feedback sample is explicitly bracket-mapped below.
    // Never accept a wall clock that jumps or replace scanout with arrival.
    s.presentation_clock_ = static_cast<clockid_t>(clock);
    s.clock_ready_ = (clock == CLOCK_MONOTONIC || clock == CLOCK_MONOTONIC_RAW) && clock_gettime(clock, &value) == 0;
    s.Emit("presentation-clock", ",\"clock_id\":" + std::to_string(clock) +
        ",\"compatible\":" + (s.clock_ready_ ? "true" : "false"));
    if (!s.clock_ready_) s.failed_ = true;
  }
  static void Geometry(void*, wl_output*, int32_t, int32_t, int32_t, int32_t, int32_t,
                       const char*, const char*, int32_t) {}
  static void Mode(void* data, wl_output*, uint32_t flags, int32_t width, int32_t height, int32_t refresh) {
    auto& out = *static_cast<Output*>(data);
    if (flags & WL_OUTPUT_MODE_CURRENT) { out.width = width; out.height = height; out.refresh = refresh; }
  }
  static void OutputDone(void* data, wl_output*) {
    auto& out = *static_cast<Output*>(data);
    out.owner->Emit("output-mode", ",\"output\":" + std::to_string(out.id) +
        ",\"width\":" + std::to_string(out.width) + ",\"height\":" + std::to_string(out.height) +
        ",\"refresh_millihz\":" + std::to_string(out.refresh) + ",\"scale\":" + std::to_string(out.scale));
  }
  static void Scale(void* data, wl_output*, int32_t scale) { static_cast<Output*>(data)->scale = scale; }
  static void Enter(void* data, wl_surface*, wl_output* output) { static_cast<State*>(data)->SurfaceOutput("surface-enter", output); }
  static void Leave(void* data, wl_surface*, wl_output* output) { static_cast<State*>(data)->SurfaceOutput("surface-leave", output); }
  void SurfaceOutput(const char* kind, wl_output* proxy) {
    ResetTiming();
    for (auto& [id, output] : outputs_)
      if (output->proxy == proxy) Emit(kind, ",\"output\":" + std::to_string(id));
  }
  static void Configure(void* data, xdg_surface* surface, uint32_t serial) {
    auto& s = *static_cast<State*>(data);
    xdg_surface_ack_configure(surface, serial); s.configured_ = true;
    s.Emit("window-configure", ",\"width\":" + std::to_string(s.width_) + ",\"height\":" + std::to_string(s.height_));
  }
  static void Size(void* data, xdg_toplevel*, int32_t width, int32_t height, wl_array*) {
    auto& s = *static_cast<State*>(data);
    if (width > 0) s.width_ = width;
    if (height > 0) s.height_ = height;
  }
  static void Closed(void* data, xdg_toplevel*) {
    auto& s = *static_cast<State*>(data);
    s.Emit("display-error", ",\"reason\":\"Window closed before the test finished\""); s.failed_ = true;
  }
  static void Bounds(void*, xdg_toplevel*, int32_t, int32_t) {}
  static void Capabilities(void*, xdg_toplevel*, wl_array*) {}
  static void Released(void* data, wl_buffer*) {
    auto& buffer = *static_cast<Buffer*>(data);
    if (buffer.gpu) {
      if (!buffer.owner->CompleteGpu(buffer)) { buffer.owner->failed_ = true; return; }
      wl_buffer_destroy(buffer.proxy); buffer.proxy = nullptr;
      buffer.gpu.reset();
    }
    buffer.busy = false;
  }
  bool CompleteGpu(Buffer& buffer) {
    bool ok = true;
    for (const auto& plane : buffer.gpu->planes) {
      dma_buf_export_sync_file completion{DMA_BUF_SYNC_WRITE, -1};
      int result;
      do { result = ioctl(plane.fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &completion); }
      while (result < 0 && errno == EINTR);
      const bool registered = result == 0 && completion.fd >= 0 && buffer.gpu->release(completion.fd);
      if (completion.fd >= 0) close(completion.fd);
      ok = registered && ok;
    }
    Emit(ok ? "gpu-buffer-release" : "display-error", ",\"reference_us\":" + std::to_string(buffer.reference) +
        ",\"release_fence_registered\":" + (ok ? "true" : "false"));
    return ok;
  }
  static void Frame(void* data, wl_callback* callback, uint32_t time) {
    auto& s = *static_cast<State*>(data);
    s.last_callback_ = s.clock_();
    s.Latched(time);
    s.Emit("frame-callback", ",\"commit\":" + std::to_string(s.callback_commit_) + ",\"callback_ms\":" + std::to_string(time));
    wl_callback_destroy(callback); s.callback_ = nullptr;
  }
  uint64_t Latched(uint32_t time) {
    const auto received = clock_();
    timespec sample{};
    if (!clock_gettime(CLOCK_MONOTONIC, &sample)) {
      const uint64_t server_us = uint64_t(sample.tv_sec) * 1000000 + sample.tv_nsec / 1000;
      const uint64_t elapsed_ms = uint32_t(server_us / 1000) - time;
      // niri timestamps callbacks with CLOCK_MONOTONIC milliseconds. Unwrap
      // those 32 bits and retain the lower bound of their 1 ms resolution.
      // Another compositor's incompatible timestamp base cannot underflow us.
      const uint64_t age_us = elapsed_ms * 1000 + server_us % 1000 + 1;
      if (age_us < received) {
        phase_.Latched(received - age_us);
        return received - age_us;
      }
    }
    return 0;
  }
  static void SourceFrame(void* data, wl_callback* callback, uint32_t time) {
    auto& s = *static_cast<State*>(data);
    const auto latch = s.Latched(time);
    for (auto& [proxy, pending] : s.feedback_)
      if (pending->commit == s.source_commit_) pending->latched = latch;
    s.Emit("source-latched", ",\"commit\":" + std::to_string(s.source_commit_) + ",\"callback_ms\":" + std::to_string(time));
    wl_callback_destroy(callback); s.source_callback_ = nullptr;
  }
  static void SyncOutput(void* data, struct wp_presentation_feedback*, wl_output* proxy) {
    auto& pending = *static_cast<Pending*>(data);
    for (auto& [id, out] : pending.owner->outputs_) if (out->proxy == proxy) pending.output = id;
  }
  static void PresentedFeedback(void* data, struct wp_presentation_feedback* proxy, uint32_t hi, uint32_t lo,
                                uint32_t ns, uint32_t refresh, uint32_t seq_hi, uint32_t seq_lo, uint32_t flags) {
    auto& pending = *static_cast<Pending*>(data); auto& s = *pending.owner;
    const uint64_t raw = ((uint64_t{hi} << 32) | lo) * 1000000000 + ns;
    const auto before = s.clock_(); timespec sample{};
    if (clock_gettime(s.presentation_clock_, &sample)) { s.failed_ = true; return; }
    const auto after = s.clock_();
    const int64_t delta = static_cast<int64_t>(before + (after - before) / 2) -
        static_cast<int64_t>(uint64_t(sample.tv_sec) * 1000000 + sample.tv_nsec / 1000);
    const int64_t mapped = static_cast<int64_t>(raw / 1000) + delta;
    if (mapped <= 0 || ns >= 1000000000) { s.failed_ = true; return; }
    WindowPresentation result{pending.commit, static_cast<uint64_t>(mapped), raw, refresh, flags,
        (uint64_t{seq_hi} << 32) | seq_lo, (after - before + 1) / 2 + 1};
    result.acquired_app_us = pending.acquired; result.submitted_app_us = pending.submitted;
    result.latched_app_us = pending.latched; result.output_epoch = pending.output_epoch;
    result.source_update = pending.source_update;
    result.stable = pending.output && refresh && (flags & WP_PRESENTATION_FEEDBACK_KIND_VSYNC);
    if (!result.stable || (s.feedback_output_ &&
        (s.feedback_output_ != pending.output || s.feedback_refresh_ != refresh))) s.ResetTiming();
    result.stable = result.stable && pending.output_epoch == s.output_epoch_;
    s.feedback_output_ = pending.output; s.feedback_refresh_ = refresh;
    s.last_feedback_ = after; s.timing_stopped_ = false;
    s.phase_.Observe(result.app_us, refresh, result.sequence, pending.output,
        result.mapping_uncertainty_us, flags & WP_PRESENTATION_FEEDBACK_KIND_VSYNC);
    s.Emit("presentation-feedback", Identity(pending) + ",\"presented_app_us\":" + std::to_string(result.app_us) +
        ",\"raw_ns\":" + std::to_string(raw) + ",\"refresh_ns\":" + std::to_string(refresh) +
        ",\"sequence\":" + std::to_string(result.sequence) + ",\"flags\":" + std::to_string(flags) +
        ",\"output\":" + std::to_string(pending.output) + ",\"clock_mapping_delta_us\":" + std::to_string(delta) +
        ",\"mapping_uncertainty_us\":" + std::to_string(result.mapping_uncertainty_us));
    s.presented_(pending.picture, result);
    if (pending.picture.reference_app_us &&
        result.app_us < pending.picture.reference_app_us + result.mapping_uncertainty_us) {
      s.Emit("display-error", Identity(pending) + ",\"reason\":\"picture presented before source reference\"");
      s.failed_ = true;
    }
    wp_presentation_feedback_destroy(proxy); s.feedback_.erase(proxy);
  }
  static void Discarded(void* data, struct wp_presentation_feedback* proxy) {
    auto& pending = *static_cast<Pending*>(data); auto& s = *pending.owner;
    s.Emit("presentation-discarded", Identity(pending));
    wp_presentation_feedback_destroy(proxy); s.feedback_.erase(proxy);
  }
  void ResetTiming() {
    phase_.Reset(); ++output_epoch_;
    if (timing_reset_) timing_reset_();
  }
  void Free(Buffer& buffer) {
    if (buffer.gpu) CompleteGpu(buffer);
    if (buffer.proxy) wl_buffer_destroy(buffer.proxy);
    if (buffer.data != MAP_FAILED) munmap(buffer.data, buffer.bytes);
    buffer = Buffer{};
  }
  bool Allocate(Buffer& buffer) {
    Free(buffer);
    if (width_ <= 0 || height_ <= 0 || uint64_t(width_) * height_ * 4 > INT32_MAX) return false;
    buffer.width = width_; buffer.height = height_; buffer.bytes = size_t(width_) * height_ * 4;
    buffer.owner = this;
    const int fd = memfd_create("alloy-reference-window", MFD_CLOEXEC);
    if (fd < 0) return false;
    if (ftruncate(fd, buffer.bytes)) { close(fd); return false; }
    buffer.data = mmap(nullptr, buffer.bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (buffer.data == MAP_FAILED) { close(fd); return false; }
    auto* pool = wl_shm_create_pool(shm_, fd, buffer.bytes); close(fd);
    buffer.proxy = wl_shm_pool_create_buffer(pool, 0, width_, height_, width_ * 4, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    static const wl_buffer_listener listener{Released};
    wl_buffer_add_listener(buffer.proxy, &listener, &buffer);
    return true;
  }
  bool Submit(std::shared_ptr<const WindowPicture> picture) {
    if ((!picture->pixels && !picture->gpu) || picture->width <= 0 || picture->height <= 0 ||
        (!picture->gpu && (picture->stride < size_t(picture->width) * 4 ||
         picture->pixels->size() < picture->stride * picture->height))) return false;
    const bool repaint = (picture->gpu ? picture->gpu == submitted_gpu_ : picture->pixels == submitted_pixels_) &&
        submitted_width_ == width_ && submitted_height_ == height_;
    Buffer* free = nullptr;
    // Repainting the unchanged image should not re-scale its pixels. Prefer
    // the released buffer already holding that immutable image.
    for (auto& buffer : buffers_)
      if (!buffer->busy && buffer->source == picture->pixels && buffer->width == width_ && buffer->height == height_) {
        free = buffer.get(); break;
      }
    if (!repaint) {
      if (!free) for (auto& buffer : buffers_) if (!buffer->busy) { free = buffer.get(); break; }
      if (!free) { buffers_.push_back(std::make_unique<Buffer>()); free = buffers_.back().get(); }
      if (picture->gpu) {
        if (!dmabuf_ || !viewporter_ || !formats_.contains({picture->gpu->format, picture->gpu->modifier})) {
          Emit("display-error", ",\"reason\":\"Native GPU format/modifier or viewport unavailable\""); return false;
        }
        Free(*free); free->owner = this; free->gpu = picture->gpu; free->reference = picture->reference_us;
        auto* params = zwp_linux_dmabuf_v1_create_params(dmabuf_);
        for (size_t i = 0; i < picture->gpu->planes.size(); ++i) {
          const auto& plane = picture->gpu->planes[i];
          zwp_linux_buffer_params_v1_add(params, plane.fd, i, plane.offset, plane.stride,
              picture->gpu->modifier >> 32, picture->gpu->modifier & 0xffffffff);
        }
        free->proxy = zwp_linux_buffer_params_v1_create_immed(params, picture->width, picture->height,
            picture->gpu->format, 0);
        zwp_linux_buffer_params_v1_destroy(params);
        static const wl_buffer_listener listener{Released};
        wl_buffer_add_listener(free->proxy, &listener, free);
        if (!viewport_) viewport_ = wp_viewporter_get_viewport(viewporter_, surface_);
      } else {
      if ((!free->proxy || free->width != width_ || free->height != height_) && !Allocate(*free)) return false;
      if (columns_.size() != size_t(width_) || source_width_ != picture->width) {
        columns_.resize(width_); source_width_ = picture->width;
        for (int x = 0; x < width_; ++x) columns_[x] = size_t(x * int64_t(picture->width) / width_) * 4;
      }
      auto* dest = static_cast<uint8_t*>(free->data);
      if (free->source != picture->pixels) for (int y = 0; y < height_; ++y) {
        auto* row = picture->pixels->data() + size_t(y * int64_t(picture->height) / height_) * picture->stride;
        if (width_ == picture->width) memcpy(dest + size_t(y) * width_ * 4, row, size_t(width_) * 4);
        else for (int x = 0; x < width_; ++x)
          memcpy(dest + (size_t(y) * width_ + x) * 4, row + columns_[x], 4);
      }
      free->source = picture->pixels;
      }
    }
    auto pending = std::make_unique<Pending>(Pending{this, ++commit_, clock_(), *picture});
    pending->callback_pending = callback_ != nullptr;
    pending->source_update = !repaint;
    pending->acquired = picture->gpu ?
        (picture->acquire_ready_app_us ? picture->acquire_ready_app_us : acquired_) : picture->ready_app_us;
    pending->output_epoch = output_epoch_;
    pending->picture.pixels.reset();
    pending->picture.gpu.reset();
    auto* feedback = wp_presentation_feedback(presentation_, surface_);
    static const wp_presentation_feedback_listener listener{SyncOutput, PresentedFeedback, Discarded};
    wp_presentation_feedback_add_listener(feedback, &listener, pending.get());
    Emit("surface-commit", Identity(*pending)); feedback_[feedback] = std::move(pending);
    if (!callback_) {
      callback_ = wl_surface_frame(surface_); callback_commit_ = commit_;
      static const wl_callback_listener frame_listener{Frame};
      wl_callback_add_listener(callback_, &frame_listener, this);
    }
    if (!repaint) {
      if (source_callback_) return false;
      source_callback_ = wl_surface_frame(surface_); source_commit_ = commit_;
      static const wl_callback_listener source_listener{SourceFrame};
      wl_callback_add_listener(source_callback_, &source_listener, this);
    }
    if (!repaint) {
      free->busy = true;
      wl_surface_attach(surface_, free->proxy, 0, 0);
    }
    wl_surface_damage(surface_, 0, 0, width_, height_);
    if (viewport_) wp_viewport_set_destination(viewport_, width_, height_);
    wl_surface_commit(surface_);
    submitted_pixels_ = picture->pixels;
    submitted_gpu_ = picture->gpu;
    submitted_picture_ = picture;
    submitted_width_ = width_; submitted_height_ = height_;
    return true;
  }
  bool Pump() {
    while (wl_display_prepare_read(display_) != 0)
      if (wl_display_dispatch_pending(display_) < 0) return false;
    int flushed = wl_display_flush(display_);
    if (flushed < 0 && errno != EAGAIN) { wl_display_cancel_read(display_); return false; }
    pollfd descriptors[] = {
        {wl_display_get_fd(display_), static_cast<short>(POLLIN | (flushed < 0 ? POLLOUT : 0)), 0},
        {wake_, POLLIN, 0}};
    const auto now = clock_();
    const uint64_t wait_us = next_due_ ? std::min<uint64_t>(5000, next_due_ > now ? next_due_ - now : 0) : 5000;
    const timespec timeout{0, static_cast<long>(wait_us * 1000)};
    int n;
    do { n = ppoll(descriptors, 2, &timeout, nullptr); } while (n < 0 && errno == EINTR);
    if (n < 0 || (descriptors[0].revents & (POLLERR | POLLHUP | POLLNVAL))) {
      wl_display_cancel_read(display_); return false;
    }
    if (descriptors[0].revents & POLLIN) { if (wl_display_read_events(display_) < 0) return false; }
    else wl_display_cancel_read(display_);
    if (descriptors[1].revents & POLLIN) { uint64_t value; const auto ignored = read(wake_, &value, sizeof(value)); (void)ignored; }
    return wl_display_dispatch_pending(display_) >= 0;
  }
  Clock clock_;
  Report report_;
  Presented presented_;
  std::function<void()> timing_reset_;
  std::ofstream log_;
  wl_display* display_ = nullptr;
  wl_registry* registry_ = nullptr;
  wl_compositor* compositor_ = nullptr;
  wl_shm* shm_ = nullptr;
  zwp_linux_dmabuf_v1* dmabuf_ = nullptr;
  wp_viewporter* viewporter_ = nullptr;
  wp_viewport* viewport_ = nullptr;
  std::set<std::pair<uint32_t, uint64_t>> formats_;
  xdg_wm_base* shell_ = nullptr;
  wp_presentation* presentation_ = nullptr;
  wl_surface* surface_ = nullptr;
  xdg_surface* shell_surface_ = nullptr;
  xdg_toplevel* toplevel_ = nullptr;
  wl_callback* callback_ = nullptr;
  wl_callback* source_callback_ = nullptr;
  bool configured_ = false, clock_ready_ = false, failed_ = false;
  clockid_t presentation_clock_ = CLOCK_MONOTONIC;
  int width_ = 960, height_ = 540;
  uint64_t commit_ = 0, callback_commit_ = 0, last_callback_ = 0;
  uint64_t source_commit_ = 0;
  uint64_t acquired_ = 0, output_epoch_ = 1, last_feedback_ = 0;
  uint32_t feedback_output_ = 0, feedback_refresh_ = 0;
  bool timing_stopped_ = false;
  const int wake_;
  uint64_t next_due_ = 0;
  PresentationClock phase_;
  int source_width_ = 0;
  int submitted_width_ = 0, submitted_height_ = 0;
  std::vector<size_t> columns_;
  std::shared_ptr<const std::vector<uint8_t>> submitted_pixels_;
  std::shared_ptr<const WindowGpuPicture> submitted_gpu_;
  std::shared_ptr<const WindowPicture> prepared_picture_;
  std::shared_ptr<const WindowPicture> submitted_picture_;
  std::vector<std::unique_ptr<Buffer>> buffers_;
  std::map<uint32_t, std::unique_ptr<Output>> outputs_;
  std::map<struct wp_presentation_feedback*, std::unique_ptr<Pending>> feedback_;
};
WaylandWindow::WaylandWindow() : state_(std::make_unique<State>()) {}
WaylandWindow::~WaylandWindow() = default;
void WaylandWindow::Wake() { state_->Wake(); }
bool WaylandWindow::Run(const std::string& root, Clock clock, Select select, Presented presented,
                        Report report, std::function<bool()> stop, std::function<void()> timing_reset) {
  return state_->Run(root, std::move(clock), std::move(select), std::move(presented), std::move(report), std::move(stop), std::move(timing_reset));
}
}  // namespace alloy::reference
