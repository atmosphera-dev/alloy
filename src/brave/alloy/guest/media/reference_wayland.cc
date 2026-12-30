// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/reference_wayland.h"
#include "brave/alloy/guest/media/reference_clipboard.h"
#include "brave/alloy/guest/media/reference_timeline.h"
#include <algorithm>
#include <cmath>
#include <cerrno>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <set>
#include <linux/dma-buf.h>
#include <linux/input-event-codes.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>
#include <utility>
#include <wayland-client.h>
#include "presentation-time-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "linux-dmabuf-unstable-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
namespace alloy::reference {
class WaylandWindow::State {
 public:
  explicit State(WindowGpuRetirements* failed_gpu)
      : failed_gpu_(failed_gpu), wake_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {}
  void Wake() const {
    const uint64_t value = 1;
    if (wake_ >= 0) { const auto ignored = write(wake_, &value, sizeof(value)); (void)ignored; }
  }
  ~State() {
    clipboard_.reset();
    if (pointer_) wl_pointer_destroy(pointer_);
    if (keyboard_) wl_keyboard_destroy(keyboard_);
    if (seat_) wl_seat_destroy(seat_);
    if (hud_role_) wl_subsurface_destroy(hud_role_);
    if (hud_) wl_surface_destroy(hud_);
    if (cursor_) wl_surface_destroy(cursor_);
    if (cursor_buffer_) Free(*cursor_buffer_);
    if (subcompositor_) wl_subcompositor_destroy(subcompositor_);
    for (auto& slot : hud_buffers_) Free(*slot);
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
  bool Run(const OutputDirectory& directory, Clock clock, Select select, Presented presented,
           Report report, std::function<bool()> stop, std::function<void()> timing_reset,
           std::shared_ptr<InteractiveWindow> interactive, Resize resize) {
    clock_ = std::move(clock); report_ = std::move(report); presented_ = std::move(presented);
    timing_reset_ = std::move(timing_reset);
    interactive_ = std::move(interactive);
    resize_ = std::move(resize);
    if (!interactive_) log_directory_ = &directory;
    if (wake_ < 0) return false;
    display_ = wl_display_connect(nullptr);
    if (!display_) return false;
    if (interactive_ && interactive_->clipboard)
      clipboard_ = std::make_unique<WaylandClipboard>(display_, interactive_->clipboard);
    registry_ = wl_display_get_registry(display_);
    static const wl_registry_listener registry_listener{Global, Removed};
    wl_registry_add_listener(registry_, &registry_listener, this);
    // Bounded poll/dispatch also handles initial globals/configure; no blocking
    // roundtrip can strand teardown if the compositor stops responding.
    const uint64_t startup = clock_();
    while (!stop() && !failed_ && !closing_) {
      if (!Pump()) { failed_ = true; break; }
      if (failed_ || closing_) break;
      // Same stopped-output criterion as media/visibility.py, applied by the
      // native output owner. It clears phase only; source/audio/recording run on.
      const auto now = clock_();
      if (!timing_stopped_ && last_feedback_ &&
          (now - last_feedback_ > 250000 || (last_callback_ && now - last_callback_ > 250000))) {
        ResetTiming(); timing_stopped_ = true;
      }
      if (!surface_ && compositor_ && shell_ && shm_ && presentation_ && clock_ready_ &&
           (!interactive_ || !interactive_->draw || subcompositor_)) {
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
        xdg_toplevel_set_title(toplevel_, interactive_ ? "Alloy click feel" : "Alloy M4 - keep this window visible");
        xdg_toplevel_set_app_id(toplevel_, "alloy-m4-reference");
        if (interactive_ && interactive_->draw) {
          hud_ = wl_compositor_create_surface(compositor_);
          hud_role_ = wl_subcompositor_get_subsurface(subcompositor_, hud_, surface_);
          wl_subsurface_set_desync(hud_role_);
          wl_subsurface_set_position(hud_role_, 8, 8);
          auto* empty = wl_compositor_create_region(compositor_);
          wl_surface_set_input_region(hud_, empty); wl_region_destroy(empty);
          xdg_toplevel_set_min_size(toplevel_, 280, 180);
        }
        wl_surface_commit(surface_);
        Emit("window-created", "");
      }
      if (!CheckConfigureDeadline(startup)) break;
      if (hud_) UpdateClick();
      // Release superseded source references even while callbacks are stopped.
      // A source commit owns its output opportunity until the compositor has
      // latched it. Advancing a mailbox meanwhile can overwrite an otherwise
      // timely picture before the compositor ever samples it.
      auto picture = source_callback_ ? submitted_picture_ :
          (prepared_picture_ ? prepared_picture_ : select(phase_.Target(clock_())));
      next_due_ = picture && !source_callback_ ? picture->next_due_app_us : 0;
      // Keep the last committed buffer until the replacement geometry arrives.
      // Do not stretch old-size pictures or retire their leases before latch.
      if (resize_ && picture && !geometry_.MatchesBuffer(picture->geometry, picture->width, picture->height)) {
        prepared_picture_.reset();
        picture.reset();
      }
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
      const bool source_changed = picture && (picture->gpu ? picture->gpu != submitted_gpu_ :
                                                             picture->pixels != submitted_pixels_);
      if (CanSubmitWindowPicture(callback_, source_callback_, configured_, picture.get(),
                                 source_changed, released_buffer)) {
        if (!Submit(std::move(picture))) { failed_ = true; break; }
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
    // Retire the imports while the renderer still owns them. Failed leases
    // survive even if this window is destroyed before the session closes.
    for (auto& slot : buffers_) if (slot->gpu) Free(*slot);
    prepared_picture_.reset();
    submitted_picture_.reset();
    submitted_gpu_.reset();
    // Do not turn unresolved feedback into a fictitious presentation at exit.
    for (auto& [proxy, pending] : feedback_)
      Emit("feedback-pending", Identity(*pending));
    clipboard_.reset();
    Emit("window-end", ",\"last_callback_app_us\":" + std::to_string(last_callback_));
    if (closing_ && !failed_) Emit("window-closed", "");
    return !failed_;
  }
  bool WriteLog() {
    if (!log_directory_) return true;
    std::ofstream log;
    log_directory_->Open(log, "display.jsonl");
    for (const auto& row : log_) log << row;
    log.close();
    log_.clear();
    return static_cast<bool>(log);
  }
 private:
  struct Buffer : WaylandBufferStorage {
    State* owner = nullptr;
    wl_buffer* proxy = nullptr;
    size_t bytes = 0;
    uint64_t reference = 0;
  };
  struct Output {
    State* owner;
    uint32_t id;
    wl_output* proxy;
    int width = 0, height = 0, refresh = 0, scale = 1;
    bool entered = false;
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
    if (interactive_) {
      if (event != "window-created" && event != "window-closed" && event != "display-error" &&
          event != "click-timing" && event != "click-started" && event != "raw-axis") return;
    } else {
      log_.push_back("{\"event\":\"" + event + "\"" + stamped + "}\n");
    }
    report_(event, stamped);
  }
  static void Global(void* data, wl_registry* registry, uint32_t id, const char* name, uint32_t version) {
    auto& s = *static_cast<State*>(data);
    if (!strcmp(name, "wl_compositor"))
      s.compositor_ = static_cast<wl_compositor*>(wl_registry_bind(registry, id, &wl_compositor_interface, std::min(version, 4u)));
    else if (!strcmp(name, "wl_shm"))
      s.shm_ = static_cast<wl_shm*>(wl_registry_bind(registry, id, &wl_shm_interface, 1));
    else if (s.interactive_ && !strcmp(name, "wl_subcompositor"))
      s.subcompositor_ = static_cast<wl_subcompositor*>(wl_registry_bind(registry, id, &wl_subcompositor_interface, 1));
    else if (s.interactive_ && !s.seat_ && !strcmp(name, "wl_seat")) {
      s.seat_id_ = id;
      s.seat_ = static_cast<wl_seat*>(wl_registry_bind(registry, id, &wl_seat_interface,
                                                     std::min(version, 8u)));
      static const wl_seat_listener listener{SeatCapabilities, SeatName};
      wl_seat_add_listener(s.seat_, &listener, &s);
      if (s.clipboard_) s.clipboard_->SetSeat(s.seat_);
    } else if (s.clipboard_ && !strcmp(name, "wl_data_device_manager") && version >= 2) {
      s.clipboard_->SetManager(static_cast<wl_data_device_manager*>(
          wl_registry_bind(registry, id, &wl_data_device_manager_interface, 2)));
    } else if (!strcmp(name, "xdg_wm_base")) {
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
    if (s.seat_ && id == s.seat_id_) {
      SeatCapabilities(data, s.seat_, 0);
      if (s.clipboard_) s.clipboard_->SetSeat(nullptr);
      wl_seat_destroy(s.seat_); s.seat_ = nullptr;
    }
    auto found = s.outputs_.find(id);
    if (found != s.outputs_.end()) {
      s.ResetTiming();
      s.Emit("output-removed", ",\"output\":" + std::to_string(id));
      wl_output_destroy(found->second->proxy); s.outputs_.erase(found);
      s.UpdateScale();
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
    out.owner->UpdateScale();
  }
  static void Scale(void* data, wl_output*, int32_t scale) { static_cast<Output*>(data)->scale = scale; }
  static void Enter(void* data, wl_surface*, wl_output* output) { static_cast<State*>(data)->SurfaceOutput("surface-enter", output); }
  static void Leave(void* data, wl_surface*, wl_output* output) { static_cast<State*>(data)->SurfaceOutput("surface-leave", output); }
  void SurfaceOutput(const char* kind, wl_output* proxy) {
    ResetTiming();
    for (auto& [id, output] : outputs_) if (output->proxy == proxy) {
      output->entered = !strcmp(kind, "surface-enter");
      Emit(kind, ",\"output\":" + std::to_string(id));
    }
    UpdateScale();
  }
  void UpdateScale() {
    int scale = 0;
    for (const auto& [id, output] : outputs_) if (output->entered)
      scale = std::max(scale, output->scale);
    // A hidden or moving surface can briefly have no output. Keep its scale
    // until the destination output is known, rather than resizing twice.
    if (scale && resize_ && scale != geometry_.scale) {
      geometry_.scale = scale;
      if (configured_) PublishGeometry();
    }
  }
  void PublishGeometry() {
    if (reported_geometry_ && *reported_geometry_ == geometry_) return;
    reported_geometry_ = geometry_;
    Emit("window-configure", ",\"width\":" + std::to_string(geometry_.width) +
        ",\"height\":" + std::to_string(geometry_.height) + ",\"scale\":" + std::to_string(geometry_.scale));
    if (resize_ && !resize_(geometry_)) {
      Emit("display-error", ",\"reason\":\"Guest view resize could not be queued\"");
      failed_ = true;
    }
  }
  static void Configure(void* data, xdg_surface* surface, uint32_t serial) {
    auto& s = *static_cast<State*>(data);
    xdg_surface_ack_configure(surface, serial); s.configured_ = true;
    s.geometry_.SuggestSize(s.suggested_width_, s.suggested_height_);
    s.PublishGeometry();
  }
  static void Size(void* data, xdg_toplevel*, int32_t width, int32_t height, wl_array*) {
    auto& s = *static_cast<State*>(data);
    s.suggested_width_ = width;
    s.suggested_height_ = height;
  }
  static void Closed(void* data, xdg_toplevel*) {
    auto& s = *static_cast<State*>(data);
    if (s.interactive_) { s.closing_ = true; return; }
    s.Emit("display-error", ",\"reason\":\"Window closed before the test finished\""); s.failed_ = true;
  }
  static void Bounds(void*, xdg_toplevel*, int32_t, int32_t) {}
  static void Capabilities(void*, xdg_toplevel*, wl_array*) {}
  static void SeatName(void*, wl_seat*, const char*) {}
  static void SeatCapabilities(void* data, wl_seat* seat, uint32_t caps) {
    auto& s = *static_cast<State*>(data);
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !s.pointer_) {
      s.pointer_ = wl_seat_get_pointer(seat);
      static const wl_pointer_listener listener = [] {
        wl_pointer_listener value{};
        value.enter = PointerEnter; value.leave = PointerLeave; value.motion = PointerMove;
        value.button = PointerButton; value.axis = PointerAxis;
        value.frame = PointerFrame; value.axis_source = PointerAxisSource;
        value.axis_stop = PointerAxisStop; value.axis_discrete = PointerAxisDiscrete;
        value.axis_value120 = PointerAxisValue120;
        return value;
      }();
      wl_pointer_add_listener(s.pointer_, &listener, &s);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && s.pointer_) {
      s.Send({WindowInput::kCaptureLost});
      wl_pointer_destroy(s.pointer_); s.pointer_ = nullptr; s.pointer_inside_ = false;
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !s.keyboard_) {
      s.keyboard_ = wl_seat_get_keyboard(seat);
      static const wl_keyboard_listener listener = [] {
        wl_keyboard_listener value{};
        value.keymap = Keymap; value.enter = KeyboardEnter; value.leave = KeyboardLeave;
        value.key = Key; value.modifiers = Modifiers;
        value.repeat_info = RepeatInfo;
        return value;
      }();
      wl_keyboard_add_listener(s.keyboard_, &listener, &s);
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && s.keyboard_) {
      s.KeyboardFocus(false);
      wl_keyboard_destroy(s.keyboard_); s.keyboard_ = nullptr;
    }
  }
  uint64_t Send(WindowInput input) {
    if (closing_ || !submitted_picture_ || !submitted_picture_->document) return 0;
    input.document = submitted_picture_->document;
    input.generation = submitted_picture_->generation;
    if (!input.captured) input.captured = clock_();
    input.x = wl_fixed_to_double(pointer_x_);
    input.y = wl_fixed_to_double(pointer_y_);
    if (!resize_) {
      input.x *= double(submitted_picture_->width) / submitted_width_;
      input.y *= double(submitted_picture_->height) / submitted_height_;
    }
    if (keyboard_focus_ && (input.document != focus_document_ || input.generation != focus_generation_) &&
        input.kind != WindowInput::kFocus) {
      auto focus = input; focus.kind = WindowInput::kFocus; focus.state = true;
      if (interactive_->input(focus)) { focus_document_ = input.document; focus_generation_ = input.generation; }
    }
    const bool press = input.kind == WindowInput::kButton && input.code == BTN_LEFT && input.state;
    if (press && interactive_->local_page) interactive_->inspect_until = input.captured + 3000000;
    const auto id = interactive_->input(input);
    if (id && press && hud_) {
      click_ = input; click_id_ = id; click_frames_.clear();
      SetHud("waiting");
      Emit("click-started", "");
    }
    return id;
  }
  static void PointerEnter(void* data, wl_pointer* pointer, uint32_t serial, wl_surface* surface, wl_fixed_t x, wl_fixed_t y) {
    auto& s = *static_cast<State*>(data);
    if (surface != s.surface_) return;
    s.pointer_inside_ = true;
    if (!s.cursor_) s.CreateCursor();
    if (s.cursor_) wl_pointer_set_cursor(pointer, serial, s.cursor_, 0, 0);
    s.pointer_x_ = x; s.pointer_y_ = y;
    s.Send({WindowInput::kEnter});
  }
  static void PointerLeave(void* data, wl_pointer*, uint32_t, wl_surface*) {
    auto& s = *static_cast<State*>(data);
    if (s.pointer_inside_) s.Send({WindowInput::kLeave});
    s.pointer_inside_ = false;
  }
  static void PointerMove(void* data, wl_pointer*, uint32_t, wl_fixed_t x, wl_fixed_t y) {
    auto& s = *static_cast<State*>(data);
    s.pointer_x_ = x; s.pointer_y_ = y;
    if (s.pointer_inside_) s.Send({WindowInput::kMove});
  }
  static void PointerButton(void* data, wl_pointer*, uint32_t, uint32_t, uint32_t button, uint32_t state) {
    auto& s = *static_cast<State*>(data);
    if (s.pointer_inside_) s.Send({.kind = WindowInput::kButton, .code = button, .state = state});
  }
  WindowInput::Axis& Axis(uint32_t axis) {
    return axis == WL_POINTER_AXIS_VERTICAL_SCROLL ? wheel_.vertical : wheel_.horizontal;
  }
  void MarkAxis() { if (!wheel_.captured) wheel_.captured = clock_(); }
  static void PointerAxis(void* data, wl_pointer* pointer, uint32_t, uint32_t axis, wl_fixed_t value) {
    auto& s = *static_cast<State*>(data);
    s.MarkAxis();
    s.Axis(axis).dip += wl_fixed_to_double(value);
    if (wl_proxy_get_version(reinterpret_cast<wl_proxy*>(pointer)) < WL_POINTER_FRAME_SINCE_VERSION)
      PointerFrame(data, pointer);
  }
  static void PointerAxisSource(void* data, wl_pointer*, uint32_t source) {
    auto& s = *static_cast<State*>(data);
    s.MarkAxis();
    s.wheel_.axis_source = source <= WL_POINTER_AXIS_SOURCE_WHEEL_TILT ? source : 4;
  }
  static void PointerAxisStop(void* data, wl_pointer*, uint32_t, uint32_t axis) {
    auto& s = *static_cast<State*>(data);
    s.MarkAxis();
    s.Axis(axis).stop = true;
  }
  static void PointerAxisValue120(void* data, wl_pointer*, uint32_t axis, int32_t value120) {
    auto& s = *static_cast<State*>(data);
    s.MarkAxis();
    auto& a = s.Axis(axis);
    a.has120 = true;
    a.value120 = static_cast<int32_t>(std::clamp(int64_t(a.value120) + value120,
        int64_t(INT32_MIN), int64_t(INT32_MAX)));
  }
  static void PointerAxisDiscrete(void* data, wl_pointer* pointer, uint32_t axis, int32_t steps) {
    PointerAxisValue120(data, pointer, axis, static_cast<int32_t>(std::clamp(
        int64_t(steps) * 120, int64_t(INT32_MIN), int64_t(INT32_MAX))));
  }
  static void PointerFrame(void* data, wl_pointer*) {
    auto& s = *static_cast<State*>(data);
    auto frame = std::exchange(s.wheel_, WindowInput{WindowInput::kWheel});
    if (!frame.captured) return;
    const auto fields = [](const WindowInput::Axis& a) {
      return "{\"dip\":" + std::to_string(a.dip) + ",\"value120\":" +
          (a.has120 ? std::to_string(a.value120) : "null") +
          ",\"stop\":" + (a.stop ? "true}" : "false}");
    };
    s.Emit("raw-axis", ",\"source\":" + std::to_string(frame.axis_source) +
        ",\"capture_us\":" + std::to_string(frame.captured) +
        ",\"horizontal\":" + fields(frame.horizontal) + ",\"vertical\":" + fields(frame.vertical));
    if (s.pointer_inside_) s.Send(frame);
  }
  static void RepeatInfo(void* data, wl_keyboard*, int32_t rate, int32_t delay) {
    auto& s = *static_cast<State*>(data);
    s.interactive_->input({.kind = WindowInput::kRepeatInfo, .repeat_rate = rate, .repeat_delay = delay});
  }
  void KeyboardFocus(bool focused) {
    keyboard_focus_ = focused;
    if (clipboard_) clipboard_->Focus(focused);
    if (Send({.kind = WindowInput::kFocus, .state = focused}) && focused) {
      focus_document_ = submitted_picture_->document;
      focus_generation_ = submitted_picture_->generation;
    } else { focus_document_ = 0; focus_generation_ = 0; }
  }
  static void KeyboardEnter(void* data, wl_keyboard*, uint32_t, wl_surface* surface, wl_array*) {
    auto& s = *static_cast<State*>(data);
    if (surface == s.surface_) s.KeyboardFocus(true);
  }
  static void KeyboardLeave(void* data, wl_keyboard*, uint32_t, wl_surface*) {
    static_cast<State*>(data)->KeyboardFocus(false);
  }
  static void Keymap(void* data, wl_keyboard*, uint32_t format, int fd, uint32_t size) {
    auto& s = *static_cast<State*>(data);
    if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1)
      s.interactive_->input({.kind = WindowInput::kKeymap, .code = size, .fd = fd});
    close(fd);
  }
  static void Key(void* data, wl_keyboard*, uint32_t serial, uint32_t, uint32_t key, uint32_t state) {
    auto& s = *static_cast<State*>(data);
    if (!s.keyboard_focus_) return;
    if (s.Send({.kind = WindowInput::kKey, .code = key, .state = state}) && state && s.clipboard_)
      s.clipboard_->Key(serial, s.submitted_picture_->document);
  }
  static void Modifiers(void* data, wl_keyboard*, uint32_t, uint32_t depressed, uint32_t latched,
                        uint32_t locked, uint32_t group) {
    static_cast<State*>(data)->interactive_->input({.kind = WindowInput::kModifiers,
        .code = depressed, .latched = latched, .locked = locked, .group = group});
  }
  void SetHud(std::string text) {
    hud_text_ = (interactive_->local_page ? "Click to screen: " : "Next frame (estimate): ") + text;
  }
  void CreateCursor() {
    auto buffer = std::make_unique<Buffer>();
    if (!Allocate(*buffer, 14, 20, WL_SHM_FORMAT_ARGB8888)) return;
    auto* pixels = reinterpret_cast<uint32_t*>(buffer->ShmPixels(14, 20));
    // A small neutral arrow; keep pointer state independent of page paint.
    for (int y = 0; y < buffer->height; ++y) {
      const int edge = y < 14 ? (y * 3) / 4 : 0;
      for (int x = 0; x < buffer->width; ++x) {
        const int tail = (y - 10) / 3;
        const bool shaft = y >= 11 && y < 19 && x >= tail && x < tail + 4;
        const bool body = y < 14 && x <= edge && (y < 11 || x < 5 || x + y <= 22);
        if (body || shaft) pixels[y * buffer->width + x] = (body && x > 0 && x < edge - 1 && y < 12) ||
            (shaft && x > tail && x < tail + 3 && y < 18) ? 0xffffffff : 0xff14181d;
      }
    }
    cursor_ = wl_compositor_create_surface(compositor_);
    wl_surface_attach(cursor_, buffer->proxy, 0, 0);
    wl_surface_damage(cursor_, 0, 0, buffer->width, buffer->height);
    wl_surface_commit(cursor_);
    cursor_buffer_ = std::move(buffer);
  }
  void ObserveClick(const WindowPicture& picture, const WindowPresentation& feedback) {
    if (!click_.captured || picture.document != click_.document || picture.generation != click_.generation ||
        picture.ready_app_us < click_.captured || feedback.app_us < click_.captured + feedback.mapping_uncertainty_us)
      return;
    if (!interactive_->local_page && !feedback.source_update) return;
    if (click_frames_.size() < 192)
      click_frames_.push_back({picture.click_marker, feedback, picture.reference_app_us});
  }
  void UpdateClick() {
    while (click_.captured && !click_frames_.empty()) {
      const auto& [marker, feedback, reference] = click_frames_.front();
      const auto receipt = interactive_->click_receipt(click_id_, click_.document);
      if (interactive_->local_page) {
        if (!receipt.ordinal) break;
        const uint64_t bits = marker ? marker->load() : 1;
        if (!bits) break;  // Readback joins by immutable frame, not arrival order.
        const auto expected = (receipt.ordinal & 65535) | (uint64_t(click_.x) << 16) | (uint64_t(click_.y) << 32);
        if (bits != ((1ULL << 48) | expected)) { click_frames_.pop_front(); continue; }
      } else {
        const auto dispatch = receipt.dispatch_app_us;
        if (!dispatch) break;
        if (reference < dispatch) { click_frames_.pop_front(); continue; }
      }
      const auto us = feedback.app_us - click_.captured;
      const auto tenths = (us + 50) / 100;
      SetHud(std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + " ms");
      Emit("click-timing", ",\"microseconds\":" + std::to_string(us) +
          ",\"presentation_flags\":" + std::to_string(feedback.flags));
      click_.captured = 0; click_frames_.clear();
      interactive_->inspect_until = 0;
    }
    if (click_.captured && clock_() - click_.captured >= 3000000) {
      click_.captured = 0; click_frames_.clear(); SetHud("no sample");
    }
    if (!hud_ || !configured_) return;
    if (hud_text_.empty()) SetHud("click to measure");
    if (hud_text_ == drawn_text_) return;
    for (auto& slot : hud_buffers_) if (!slot->busy) { DrawHud(*slot); return; }
    if (hud_buffers_.size() < 2) {
      auto slot = std::make_unique<Buffer>();
      if (!Allocate(*slot, 252, 32)) { failed_ = true; return; }
      hud_buffers_.push_back(std::move(slot));
      DrawHud(*hud_buffers_.back());
    }
  }
  void DrawHud(Buffer& buffer) {
    auto* pixels = buffer.ShmPixels(buffer.width, buffer.height);
    if (!pixels) { failed_ = true; return; }
    interactive_->draw(pixels, buffer.width, buffer.height, hud_text_);
    wl_surface_attach(hud_, buffer.proxy, 0, 0);
    wl_surface_damage(hud_, 0, 0, buffer.width, buffer.height);
    wl_surface_commit(hud_);
    buffer.busy = true;
    drawn_text_ = hud_text_;
  }
  static void Released(void* data, wl_buffer*) {
    auto& buffer = *static_cast<Buffer*>(data);
    buffer.busy = false;
    if (buffer.gpu) {
      if (!buffer.owner->CompleteGpu(buffer)) { buffer.owner->failed_ = true; return; }
      buffer.gpu.reset();
      buffer.owner->Free(buffer);
    }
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
    if (s.interactive_) s.ObserveClick(pending.picture, result);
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
    if (buffer.gpu)
      failed_gpu_->RetireImportedGpu(buffer.gpu, [&] { return !buffer.busy && CompleteGpu(buffer); });
    if (buffer.proxy) wl_buffer_destroy(buffer.proxy);
    if (buffer.data != MAP_FAILED) munmap(buffer.data, buffer.bytes);
    buffer = Buffer{};
  }
  bool Allocate(Buffer& buffer, int width, int height, uint32_t format = WL_SHM_FORMAT_XRGB8888) {
    Free(buffer);
    if (width <= 0 || height <= 0 || uint64_t(width) * height * 4 > INT32_MAX) return false;
    const size_t bytes = size_t(width) * height * 4;
    const int fd = memfd_create("alloy-reference-window", MFD_CLOEXEC);
    if (fd < 0) return false;
    if (ftruncate(fd, bytes)) { close(fd); return false; }
    buffer.bytes = bytes;
    buffer.data = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (!buffer.data || buffer.data == MAP_FAILED) { close(fd); Free(buffer); return false; }
    auto* pool = wl_shm_create_pool(shm_, fd, bytes);
    close(fd);
    if (!pool) { Free(buffer); return false; }
    buffer.proxy = wl_shm_pool_create_buffer(pool, 0, width, height, width * 4, format);
    wl_shm_pool_destroy(pool);
    static const wl_buffer_listener listener{Released};
    if (!buffer.proxy || wl_buffer_add_listener(buffer.proxy, &listener, &buffer) < 0) {
      Free(buffer);
      return false;
    }
    buffer.owner = this;
    buffer.width = width;
    buffer.height = height;
    buffer.backing = BufferBacking::kShm;
    return true;
  }
  bool Submit(std::shared_ptr<const WindowPicture> picture) {
    const int width_ = geometry_.width, height_ = geometry_.height;
    const int buffer_width = resize_ ? picture->width : width_;
    const int buffer_height = resize_ ? picture->height : height_;
    if ((!picture->pixels && !picture->gpu) || picture->width <= 0 || picture->height <= 0 ||
        (!picture->gpu && (picture->stride < size_t(picture->width) * 4 ||
         picture->pixels->size() < picture->stride * picture->height))) return false;
    const bool repaint = (picture->gpu ? picture->gpu == submitted_gpu_ : picture->pixels == submitted_pixels_) &&
        submitted_width_ == width_ && submitted_height_ == height_;
    Buffer* free = nullptr;
    // Repainting the unchanged image should not re-scale its pixels. Prefer
    // the released buffer already holding that immutable image.
    for (auto& buffer : buffers_)
      if (buffer->MatchesShmSource(*picture, buffer_width, buffer_height)) {
        free = buffer.get(); break;
      }
    if (!repaint) {
      if (!free) for (auto& buffer : buffers_) if (!buffer->busy) { free = buffer.get(); break; }
      if (!free) { buffers_.push_back(std::make_unique<Buffer>()); free = buffers_.back().get(); }
      if (picture->gpu) {
        if (!failed_gpu_ || !dmabuf_ || (!resize_ && !viewporter_) ||
            !formats_.contains({picture->gpu->format, picture->gpu->modifier})) {
          Emit("display-error", ",\"reason\":\"Native GPU format/modifier or viewport unavailable\""); return false;
        }
        Free(*free);
        auto* params = zwp_linux_dmabuf_v1_create_params(dmabuf_);
        if (!params) return false;
        for (size_t i = 0; i < picture->gpu->planes.size(); ++i) {
          const auto& plane = picture->gpu->planes[i];
          zwp_linux_buffer_params_v1_add(params, plane.fd, i, plane.offset, plane.stride,
              picture->gpu->modifier >> 32, picture->gpu->modifier & 0xffffffff);
        }
        free->proxy = zwp_linux_buffer_params_v1_create_immed(params, picture->width, picture->height,
            picture->gpu->format, 0);
        zwp_linux_buffer_params_v1_destroy(params);
        static const wl_buffer_listener listener{Released};
        if (!free->proxy || wl_buffer_add_listener(free->proxy, &listener, free) < 0) {
          Free(*free);
          return false;
        }
        free->owner = this;
        free->gpu = picture->gpu;
        free->reference = picture->reference_us;
        free->width = picture->width;
        free->height = picture->height;
        free->backing = BufferBacking::kGpu;
        if (!resize_ && !viewport_) viewport_ = wp_viewporter_get_viewport(viewporter_, surface_);
      } else {
        if (!free->IsShm(buffer_width, buffer_height) &&
            !Allocate(*free, buffer_width, buffer_height)) return false;
        if (!free->MatchesShmSource(*picture, buffer_width, buffer_height)) {
          if (buffer_width != picture->width &&
              (columns_.size() != size_t(buffer_width) || source_width_ != picture->width)) {
            columns_.resize(buffer_width);
            source_width_ = picture->width;
            for (int x = 0; x < buffer_width; ++x)
              columns_[x] = size_t(x * int64_t(picture->width) / buffer_width) * 4;
          }
          auto* dest = free->ShmPixels(buffer_width, buffer_height);
          for (int y = 0; y < buffer_height; ++y) {
            auto* row = picture->pixels->data() +
                size_t(y * int64_t(picture->height) / buffer_height) * picture->stride;
            if (buffer_width == picture->width)
              memcpy(dest + size_t(y) * buffer_width * 4, row, size_t(buffer_width) * 4);
            else for (int x = 0; x < buffer_width; ++x)
              memcpy(dest + (size_t(y) * buffer_width + x) * 4, row + columns_[x], 4);
          }
          free->source = picture->pixels;
        }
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
    const int scale = resize_ ? static_cast<int>(geometry_.scale) : 1;
    Emit("surface-commit", Identity(*pending) +
        ",\"buffer_width\":" + std::to_string(repaint ? submitted_buffer_width_ : free->width) +
        ",\"buffer_height\":" + std::to_string(repaint ? submitted_buffer_height_ : free->height) +
        ",\"buffer_scale\":" + std::to_string(scale));
    feedback_[feedback] = std::move(pending);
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
      submitted_buffer_width_ = free->width;
      submitted_buffer_height_ = free->height;
      wl_surface_attach(surface_, free->proxy, 0, 0);
    }
    wl_surface_damage(surface_, 0, 0, width_, height_);
    if (resize_) wl_surface_set_buffer_scale(surface_, scale);
    if (viewport_ && !resize_) wp_viewport_set_destination(viewport_, width_, height_);
    wl_surface_commit(surface_);
    submitted_pixels_ = picture->pixels;
    submitted_gpu_ = picture->gpu;
    submitted_picture_ = picture;
    submitted_width_ = width_; submitted_height_ = height_;
    return true;
  }
  bool CheckConfigureDeadline(uint64_t startup) {
    if (configured_ || clock_() - startup <= 10000000) return true;
    Emit("display-error", ",\"reason\":\"Wayland configure or required presentation protocol unavailable\"");
    failed_ = true;
    return false;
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
    const uint64_t repeat = interactive_ && interactive_->repeat_deadline ? interactive_->repeat_deadline() : 0;
    const uint64_t due = next_due_ && repeat ? std::min(next_due_, repeat) : std::max(next_due_, repeat);
    const uint64_t wait_us = due ? std::min<uint64_t>(5000, due > now ? due - now : 0) : 5000;
    const timespec timeout{0, static_cast<long>(wait_us * 1000)};
    int n;
    do { n = ppoll(descriptors, 2, &timeout, nullptr); } while (n < 0 && errno == EINTR);
    if (n < 0 || (descriptors[0].revents & (POLLERR | POLLHUP | POLLNVAL))) {
      wl_display_cancel_read(display_); return false;
    }
    if (descriptors[0].revents & POLLIN) { if (wl_display_read_events(display_) < 0) return false; }
    else wl_display_cancel_read(display_);
    if (descriptors[1].revents & POLLIN) { uint64_t value; const auto ignored = read(wake_, &value, sizeof(value)); (void)ignored; }
    if (wl_display_dispatch_pending(display_) < 0) return false;
    if (clipboard_)
      clipboard_->Pump(submitted_picture_ ? submitted_picture_->document : 0, clock_());
    if (repeat && !closing_ && clock_() >= repeat) {
      interactive_->input({.kind = WindowInput::kRepeatTick, .captured = clock_()});
    }
    return true;
  }
  Clock clock_;
  Report report_;
  Presented presented_;
  std::function<void()> timing_reset_;
  const OutputDirectory* log_directory_ = nullptr;
  std::deque<std::string> log_;
  std::shared_ptr<InteractiveWindow> interactive_;
  std::unique_ptr<WaylandClipboard> clipboard_;
  wl_seat* seat_ = nullptr;
  wl_pointer* pointer_ = nullptr;
  wl_keyboard* keyboard_ = nullptr;
  wl_subcompositor* subcompositor_ = nullptr;
  wl_subsurface* hud_role_ = nullptr;
  wl_surface* hud_ = nullptr;
  wl_surface* cursor_ = nullptr;
  std::unique_ptr<Buffer> cursor_buffer_;
  uint32_t seat_id_ = 0;
  bool pointer_inside_ = false, keyboard_focus_ = false, closing_ = false;
  wl_fixed_t pointer_x_ = 0, pointer_y_ = 0;
  WindowInput wheel_{WindowInput::kWheel};
  uint64_t focus_document_ = 0, focus_generation_ = 0;
  uint64_t click_id_ = 0;
  WindowInput click_{WindowInput::kButton};
  struct ClickFrame {
    std::shared_ptr<std::atomic<uint64_t>> marker;
    WindowPresentation feedback;
    uint64_t reference_app_us;
  };
  std::deque<ClickFrame> click_frames_;
  std::string hud_text_, drawn_text_;
  std::vector<std::unique_ptr<Buffer>> hud_buffers_;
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
  WindowGeometry geometry_;
  int submitted_buffer_width_ = 0, submitted_buffer_height_ = 0;
  int suggested_width_ = 0, suggested_height_ = 0;
  std::optional<WindowGeometry> reported_geometry_;
  Resize resize_;
  uint64_t commit_ = 0, callback_commit_ = 0, last_callback_ = 0;
  uint64_t source_commit_ = 0;
  uint64_t acquired_ = 0, output_epoch_ = 1, last_feedback_ = 0;
  uint32_t feedback_output_ = 0, feedback_refresh_ = 0;
  bool timing_stopped_ = false;
  WindowGpuRetirements* const failed_gpu_;
  const int wake_;
  uint64_t next_due_ = 0;
  PresentationClock phase_;
  int source_width_ = 0;
  int submitted_width_ = 0, submitted_height_ = 0;
  std::vector<size_t> columns_;
  std::shared_ptr<const PixelStorage> submitted_pixels_;
  std::shared_ptr<const WindowGpuPicture> submitted_gpu_;
  std::shared_ptr<const WindowPicture> prepared_picture_;
  std::shared_ptr<const WindowPicture> submitted_picture_;
  std::vector<std::unique_ptr<Buffer>> buffers_;
  std::map<uint32_t, std::unique_ptr<Output>> outputs_;
  std::map<struct wp_presentation_feedback*, std::unique_ptr<Pending>> feedback_;
};
WaylandWindow::WaylandWindow(WindowGpuRetirements* failed_gpu) : state_(std::make_unique<State>(failed_gpu)) {}
WaylandWindow::~WaylandWindow() = default;
void WaylandWindow::Wake() { state_->Wake(); }
bool WaylandWindow::WriteLog() { return state_->WriteLog(); }
bool WaylandWindow::Run(const OutputDirectory& directory, Clock clock, Select select, Presented presented,
                        Report report, std::function<bool()> stop, std::function<void()> timing_reset,
                        std::shared_ptr<InteractiveWindow> interactive, Resize resize) {
  return state_->Run(directory, std::move(clock), std::move(select), std::move(presented), std::move(report),
                     std::move(stop), std::move(timing_reset), std::move(interactive), std::move(resize));
}
}  // namespace alloy::reference
