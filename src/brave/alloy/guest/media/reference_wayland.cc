// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/reference_wayland.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <map>
#include <poll.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include "presentation-time-client-protocol.h"
#include "xdg-shell-client-protocol.h"
namespace alloy::reference {
class WaylandWindow::State {
 public:
  ~State() {
    for (auto& [proxy, pending] : feedback_) wp_presentation_feedback_destroy(proxy);
    if (callback_) wl_callback_destroy(callback_);
    for (auto& slot : buffers_) Free(*slot);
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
  }
  bool Run(const std::string& root, Clock clock, Select select, Presented presented,
           Report report, std::function<bool()> stop) {
    clock_ = std::move(clock); report_ = std::move(report); presented_ = std::move(presented);
    log_.open(root + "/display.jsonl");
    if (!log_) return false;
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
      auto picture = select();
      if (configured_ && !callback_ && picture) {
        if (!Submit(std::move(picture))) { failed_ = true; break; }
      }
      if (!configured_ && clock_() - startup > 10000000) {
        Emit("display-error", ",\"reason\":\"Wayland configure or required presentation protocol unavailable\"");
        failed_ = true;
      }
    }
    // Do not turn unresolved feedback into a fictitious presentation at exit.
    for (auto& [proxy, pending] : feedback_)
      Emit("feedback-pending", Identity(*pending));
    Emit("window-end", ",\"last_callback_app_us\":" + std::to_string(last_callback_));
    return !failed_;
  }
 private:
  struct Buffer {
    wl_buffer* proxy = nullptr;
    void* data = MAP_FAILED;
    size_t bytes = 0;
    int width = 0, height = 0;
    bool busy = false;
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
  };
  static std::string Identity(const Pending& pending) {
    return ",\"commit\":" + std::to_string(pending.commit) +
        ",\"submitted_app_us\":" + std::to_string(pending.submitted) + pending.picture.fields;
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
  static void Removed(void* data, wl_registry*, uint32_t id) {
    auto& s = *static_cast<State*>(data);
    auto found = s.outputs_.find(id);
    if (found != s.outputs_.end()) {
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
  static void Released(void* data, wl_buffer*) { static_cast<Buffer*>(data)->busy = false; }
  static void Frame(void* data, wl_callback* callback, uint32_t time) {
    auto& s = *static_cast<State*>(data);
    s.last_callback_ = s.clock_();
    s.Emit("frame-callback", ",\"commit\":" + std::to_string(s.commit_) + ",\"callback_ms\":" + std::to_string(time));
    wl_callback_destroy(callback); s.callback_ = nullptr;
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
    s.Emit("presentation-feedback", Identity(pending) + ",\"presented_app_us\":" + std::to_string(result.app_us) +
        ",\"raw_ns\":" + std::to_string(raw) + ",\"refresh_ns\":" + std::to_string(refresh) +
        ",\"sequence\":" + std::to_string(result.sequence) + ",\"flags\":" + std::to_string(flags) +
        ",\"output\":" + std::to_string(pending.output) + ",\"clock_mapping_delta_us\":" + std::to_string(delta) +
        ",\"mapping_uncertainty_us\":" + std::to_string(result.mapping_uncertainty_us));
    s.presented_(pending.picture, result);
    wp_presentation_feedback_destroy(proxy); s.feedback_.erase(proxy);
  }
  static void Discarded(void* data, struct wp_presentation_feedback* proxy) {
    auto& pending = *static_cast<Pending*>(data); auto& s = *pending.owner;
    s.Emit("presentation-discarded", Identity(pending));
    wp_presentation_feedback_destroy(proxy); s.feedback_.erase(proxy);
  }
  static void Free(Buffer& buffer) {
    if (buffer.proxy) wl_buffer_destroy(buffer.proxy);
    if (buffer.data != MAP_FAILED) munmap(buffer.data, buffer.bytes);
    buffer = Buffer{};
  }
  bool Allocate(Buffer& buffer) {
    Free(buffer);
    if (width_ <= 0 || height_ <= 0 || uint64_t(width_) * height_ * 4 > INT32_MAX) return false;
    buffer.width = width_; buffer.height = height_; buffer.bytes = size_t(width_) * height_ * 4;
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
    if (!picture->pixels || picture->width <= 0 || picture->height <= 0 ||
        picture->stride < size_t(picture->width) * 4 ||
        picture->pixels->size() < picture->stride * picture->height) return false;
    Buffer* free = nullptr;
    for (auto& buffer : buffers_) if (!buffer->busy) { free = buffer.get(); break; }
    if (!free) { buffers_.push_back(std::make_unique<Buffer>()); free = buffers_.back().get(); }
    if ((free->width != width_ || free->height != height_) && !Allocate(*free)) return false;
    auto* dest = static_cast<uint8_t*>(free->data);
    for (int y = 0; y < height_; ++y) {
      auto* row = picture->pixels->data() + size_t(y * int64_t(picture->height) / height_) * picture->stride;
      if (width_ == picture->width) memcpy(dest + size_t(y) * width_ * 4, row, size_t(width_) * 4);
      else for (int x = 0; x < width_; ++x)
        memcpy(dest + (size_t(y) * width_ + x) * 4, row + size_t(x * int64_t(picture->width) / width_) * 4, 4);
    }
    auto pending = std::make_unique<Pending>(Pending{this, ++commit_, clock_(), *picture});
    pending->picture.pixels.reset();
    auto* feedback = wp_presentation_feedback(presentation_, surface_);
    static const wp_presentation_feedback_listener listener{SyncOutput, PresentedFeedback, Discarded};
    wp_presentation_feedback_add_listener(feedback, &listener, pending.get());
    Emit("surface-commit", Identity(*pending)); feedback_[feedback] = std::move(pending);
    callback_ = wl_surface_frame(surface_);
    static const wl_callback_listener frame_listener{Frame};
    wl_callback_add_listener(callback_, &frame_listener, this);
    free->busy = true;
    wl_surface_attach(surface_, free->proxy, 0, 0);
    wl_surface_damage(surface_, 0, 0, width_, height_);
    wl_surface_commit(surface_);
    return true;
  }
  bool Pump() {
    while (wl_display_prepare_read(display_) != 0)
      if (wl_display_dispatch_pending(display_) < 0) return false;
    int flushed = wl_display_flush(display_);
    if (flushed < 0 && errno != EAGAIN) { wl_display_cancel_read(display_); return false; }
    pollfd descriptor{wl_display_get_fd(display_), static_cast<short>(POLLIN | (flushed < 0 ? POLLOUT : 0)), 0};
    int n;
    do { n = poll(&descriptor, 1, 5); } while (n < 0 && errno == EINTR);
    if (n < 0 || (descriptor.revents & (POLLERR | POLLHUP | POLLNVAL))) {
      wl_display_cancel_read(display_); return false;
    }
    if (descriptor.revents & POLLIN) { if (wl_display_read_events(display_) < 0) return false; }
    else wl_display_cancel_read(display_);
    return wl_display_dispatch_pending(display_) >= 0;
  }
  Clock clock_;
  Report report_;
  Presented presented_;
  std::ofstream log_;
  wl_display* display_ = nullptr;
  wl_registry* registry_ = nullptr;
  wl_compositor* compositor_ = nullptr;
  wl_shm* shm_ = nullptr;
  xdg_wm_base* shell_ = nullptr;
  wp_presentation* presentation_ = nullptr;
  wl_surface* surface_ = nullptr;
  xdg_surface* shell_surface_ = nullptr;
  xdg_toplevel* toplevel_ = nullptr;
  wl_callback* callback_ = nullptr;
  bool configured_ = false, clock_ready_ = false, failed_ = false;
  clockid_t presentation_clock_ = CLOCK_MONOTONIC;
  int width_ = 960, height_ = 540;
  uint64_t commit_ = 0, last_callback_ = 0;
  std::vector<std::unique_ptr<Buffer>> buffers_;
  std::map<uint32_t, std::unique_ptr<Output>> outputs_;
  std::map<struct wp_presentation_feedback*, std::unique_ptr<Pending>> feedback_;
};
WaylandWindow::WaylandWindow() : state_(std::make_unique<State>()) {}
WaylandWindow::~WaylandWindow() = default;
bool WaylandWindow::Run(const std::string& root, Clock clock, Select select, Presented presented,
                        Report report, std::function<bool()> stop) {
  return state_->Run(root, std::move(clock), std::move(select), std::move(presented), std::move(report), std::move(stop));
}
}  // namespace alloy::reference
