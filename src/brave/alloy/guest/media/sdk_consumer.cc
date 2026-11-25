// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Reference app/test consumer. Uses only the translated Alloy public SDK.
#include "include/alloy/alloy_guest_session.h"
#include "include/cef_api_hash.h"
#include "include/cef_parser.h"
#include "brave/alloy/guest/media/reference_player.h"
#include "brave/alloy/guest/media/reference_wayland.h"
#include <cairo/cairo.h>
#include <linux/input-event-codes.h>
#include <sys/mman.h>
#include <xkbcommon/xkbcommon.h>
#include <csignal>
#include <algorithm>
#include <atomic>
#include <sys/stat.h>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
namespace {
std::mutex output_mutex;
std::string Quote(const std::string& text) {
  std::ostringstream out; out << '"';
  for (unsigned char c : text) {
    if (c == '\\' || c == '"') out << '\\' << c;
    else if (c < 32) out << "\\u" << std::hex << std::setw(4) << std::setfill('0') << int(c);
    else out << c;
  }
  out << '"'; return out.str();
}
void Event(const std::string& name, const std::string& fields = {}) {
  std::lock_guard lock(output_mutex);
  std::cout << "GUEST_MEDIA_EVENT {\"event\":" << Quote(name) << ",\"thread\":"
            << std::hash<std::thread::id>{}(std::this_thread::get_id()) << fields << "}" << std::endl;
}
uint64_t Hash(const void* data, size_t bytes) {
  uint64_t hash = 1469598103934665603ULL;
  for (size_t i = 0; i < bytes; ++i) hash = (hash ^ static_cast<const uint8_t*>(data)[i]) * 1099511628211ULL;
  return hash;
}
using alloy::reference::InteractiveWindow;
using alloy::reference::WindowInput;
class Keyboard {
 public:
  ~Keyboard() { xkb_state_unref(state_); xkb_context_unref(context_); }
  void Keymap(int fd, uint32_t size) {
    if (!context_ || !size) return;
    const auto bytes = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (bytes == MAP_FAILED) return;
    auto* keymap = xkb_keymap_new_from_buffer(context_, static_cast<const char*>(bytes), size - 1,
        XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(bytes, size);
    if (!keymap) return;
    auto* state = xkb_state_new(keymap);
    xkb_keymap_unref(keymap);
    if (state) { xkb_state_unref(state_); state_ = state; }
  }
  void Modifiers(const WindowInput& event) {
    if (state_) xkb_state_update_mask(state_, event.code, event.latched, event.locked, 0, 0, event.group);
  }
  uint32_t Flags() const {
    uint32_t flags = 0;
    if (Active(XKB_MOD_NAME_SHIFT)) flags |= EVENTFLAG_SHIFT_DOWN;
    if (Active(XKB_MOD_NAME_CTRL)) flags |= EVENTFLAG_CONTROL_DOWN;
    if (Active(XKB_MOD_NAME_ALT)) flags |= EVENTFLAG_ALT_DOWN;
    if (Active(XKB_MOD_NAME_LOGO)) flags |= EVENTFLAG_COMMAND_DOWN;
    if (Active(XKB_MOD_NAME_CAPS)) flags |= EVENTFLAG_CAPS_LOCK_ON;
    if (Active(XKB_MOD_NAME_NUM)) flags |= EVENTFLAG_NUM_LOCK_ON;
    return flags;
  }
  uint64_t Send(CefRefPtr<AlloyGuestStream> stream, const WindowInput& input) const {
    if (!state_) return 0;
    const auto code = input.code + 8;  // XKB keycodes are evdev codes + 8.
    auto* keymap = xkb_state_get_keymap(state_);
    const xkb_keysym_t* plain = nullptr;
    auto symbol = xkb_state_key_get_one_sym(state_, code);
    if (xkb_keymap_key_get_syms_by_level(keymap, code, xkb_state_key_get_layout(state_, code), 0, &plain) == 1)
      symbol = plain[0];
    auto send = [&](const CefKeyEvent& event) {
      return stream->SendKey("wayland", input.document, input.generation, event, input.captured);
    };
    CefKeyEvent event;
    event.type = input.state ? KEYEVENT_RAWKEYDOWN : KEYEVENT_KEYUP;
    event.native_key_code = code;
    event.windows_key_code = VirtualKey(symbol);
    event.modifiers = Flags();
    event.is_system_key = (event.modifiers & EVENTFLAG_ALT_DOWN) != 0;
    const auto text = xkb_state_key_get_utf32(state_, code);
    const auto unmodified = xkb_keysym_to_utf32(symbol);
    if (text <= 0xffff) event.character = text;
    if (unmodified <= 0xffff) event.unmodified_character = unmodified;
    const auto id = send(event);
    if (id && input.state && (text >= 32 || text == '\r') && text != 127 &&
        !(event.modifiers & (EVENTFLAG_CONTROL_DOWN | EVENTFLAG_COMMAND_DOWN))) {
      event.type = KEYEVENT_CHAR;
      // Unlike a physical key, CEF CHAR takes its value in windows_key_code.
      auto send_unit = [&](uint16_t unit) {
        event.windows_key_code = event.character = unit;
        send(event);
      };
      if (text <= 0xffff) send_unit(text);
      else { send_unit(0xd800 + ((text - 0x10000) >> 10)); send_unit(0xdc00 + (text & 1023)); }
    }
    return id;
  }
 private:
  bool Active(const char* name) const {
    return state_ && xkb_state_mod_name_is_active(state_, name, XKB_STATE_MODS_EFFECTIVE) > 0;
  }
  static int VirtualKey(xkb_keysym_t symbol) {
    if (symbol >= XKB_KEY_a && symbol <= XKB_KEY_z) return 'A' + symbol - XKB_KEY_a;
    if ((symbol >= XKB_KEY_A && symbol <= XKB_KEY_Z) || (symbol >= XKB_KEY_0 && symbol <= XKB_KEY_9)) return symbol;
    if (symbol >= XKB_KEY_F1 && symbol <= XKB_KEY_F24) return 0x70 + symbol - XKB_KEY_F1;
    const auto plain = xkb_keysym_to_utf32(symbol);
    switch (symbol) {
      case XKB_KEY_BackSpace: return 0x08;
      case XKB_KEY_Tab: case XKB_KEY_ISO_Left_Tab: return 0x09;
      case XKB_KEY_Return: case XKB_KEY_KP_Enter: return 0x0d;
      case XKB_KEY_Shift_L: case XKB_KEY_Shift_R: return 0x10;
      case XKB_KEY_Control_L: case XKB_KEY_Control_R: return 0x11;
      case XKB_KEY_Alt_L: case XKB_KEY_Alt_R: return 0x12;
      case XKB_KEY_Escape: return 0x1b;
      case XKB_KEY_Page_Up: return 0x21;
      case XKB_KEY_Page_Down: return 0x22;
      case XKB_KEY_End: return 0x23;
      case XKB_KEY_Home: return 0x24;
      case XKB_KEY_Left: return 0x25;
      case XKB_KEY_Up: return 0x26;
      case XKB_KEY_Right: return 0x27;
      case XKB_KEY_Down: return 0x28;
      case XKB_KEY_Insert: return 0x2d;
      case XKB_KEY_Delete: return 0x2e;
      case XKB_KEY_semicolon: return 0xba;
      case XKB_KEY_equal: return 0xbb;
      case XKB_KEY_comma: return 0xbc;
      case XKB_KEY_minus: return 0xbd;
      case XKB_KEY_period: return 0xbe;
      case XKB_KEY_slash: return 0xbf;
      case XKB_KEY_grave: return 0xc0;
      case XKB_KEY_bracketleft: return 0xdb;
      case XKB_KEY_backslash: return 0xdc;
      case XKB_KEY_bracketright: return 0xdd;
      case XKB_KEY_apostrophe: return 0xde;
      default: return plain == ' ' ? ' ' : 0;
    }
  }
  xkb_context* context_ = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  xkb_state* state_ = nullptr;
};
void DrawClickTiming(void* data, int width, int height, const std::string& text) {
  auto* surface = cairo_image_surface_create_for_data(static_cast<unsigned char*>(data), CAIRO_FORMAT_RGB24,
      width, height, width * 4);
  auto* context = cairo_create(surface);
  cairo_set_source_rgb(context, .10, .12, .15); cairo_paint(context);
  cairo_set_source_rgb(context, .96, .97, .99);
  cairo_select_font_face(context, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
  cairo_set_font_size(context, 14);
  cairo_font_extents_t metrics{};
  cairo_font_extents(context, &metrics);
  cairo_move_to(context, 10, (height + metrics.ascent - metrics.descent) / 2);
  cairo_show_text(context, text.c_str());
  cairo_surface_flush(surface);
  cairo_destroy(context); cairo_surface_destroy(surface);
}
class Consumer final : public AlloyGuestSessionHandler, public AlloyGuestViewHandler,
                       public AlloyGuestStreamHandler, public AlloyGuestMediaHandler {
 public:
  bool Start(bool developmental, const std::string& node, const std::string& display, bool window, bool native_timing) {
    wayland_window_ = window;
    native_timing_ = native_timing;
    const std::string protection = developmental ? "unavailable" : "data-writes-denied";
    auto settings = node.empty()
        ? AlloyCreateGuestSettings("memory", "keep", protection, developmental, "")
        : AlloyCreateGuestGpuSettings("memory", "keep", protection, developmental, "", node, display, true);
    gpu_mode_ = !node.empty();
    if (gpu_mode_) {
      struct stat device{};
      if (stat(node.c_str(), &device) || !S_ISCHR(device.st_mode)) return false;
      adapter_ = device.st_rdev;
      gpu_reader_ = std::make_unique<alloy::reference::GpuReader>(node);
    }
    auto session = AlloyStartGuestSession(settings, this);
    if (!session) return false;
    std::lock_guard lock(mutex_); if (!session_) session_ = session;
    return true;
  }
  void OnPrepared(CefRefPtr<AlloyGuestSession> session, CefRefPtr<AlloyGuestProtection> report,
                    CefRefPtr<AlloyGuestCapabilities> caps) override {
    { std::lock_guard lock(mutex_); session_ = session; }
    Event("prepared", ",\"media\":" + std::string(caps->IsAvailable("media") ? "true" : "false") +
          ",\"protection\":" + Quote(report->GetFilesystem().ToString()) +
          ",\"limits\":" + Quote(report->GetLimits().ToString()));
    session->Accept();
  }
  void OnStateChanged(CefRefPtr<AlloyGuestSession> session, const CefString& state) override {
    Event("state", ",\"state\":" + Quote(state.ToString()));
    if (state == "ACTIVE") session->CreateView(1920, 1080, this);
  }
  void OnClosed(CefRefPtr<AlloyGuestSession>, const CefString& reason) override {
    Event("closed", ",\"reason\":" + Quote(reason.ToString()));
    std::lock_guard lock(mutex_);
    closed_ = true; failed_ = reason != "closed";
    session_ = nullptr; view_ = nullptr; stream_ = nullptr; media_ = nullptr;
    cv_.notify_all();
  }
  void OnReady(CefRefPtr<AlloyGuestView> view) override {
    auto stream = view->GetStream(); auto media = view->GetMedia();
    {
      std::lock_guard lock(mutex_); view_ = view; stream_ = stream; media_ = media;
    }
    bool audio = media && media->Start(this, 48000, CEF_CHANNEL_LAYOUT_STEREO, 480, 64, 1024 * 1024);
    bool picture = stream && stream->Start(this, 16, 1920ULL * 1080 * 4 * 16);
    Event("start-queued", ",\"audio\":" + std::string(audio ? "true" : "false") +
          ",\"picture\":" + (picture ? "true" : "false"));
    if (picture) stream->Configure(1920, 1080, 1, 60);
    if (audio) media->SynchronizeClock();
  }
  void OnTitleChanged(CefRefPtr<AlloyGuestView>, uint64_t document, const CefString& title) override {
    AdmitDocument(document);
    if (interactive_) return;
    Event("title", ",\"document\":" + std::to_string(document) + ",\"title\":" + Quote(title.ToString()));
  }
  void OnNavigationComplete(CefRefPtr<AlloyGuestView>, uint64_t request,
                            uint64_t document, int status) override {
    Event("load", ",\"request\":" + std::to_string(request) +
          ",\"document\":" + std::to_string(document) + ",\"status\":" + std::to_string(status));
  }
  void AdmitDocument(uint64_t document) {
    // A terminal navigation outcome need not represent an admitted document.
    // Like the stream reference consumer, track ownership from live delivery.
    if (!document) return;
    std::lock_guard lock(mutex_);
    document_ = document;
  }
  void OnClosed(CefRefPtr<AlloyGuestView>, const CefString& reason) override {
    Event("view-closed", ",\"reason\":" + Quote(reason.ToString()));
  }
  void OnConfigured(uint64_t generation, int width, int height, double scale) override {
    { std::lock_guard lock(mutex_); geometry_ = generation; }
    Event("configured", ",\"generation\":" + std::to_string(generation) +
          ",\"width\":" + std::to_string(width) + ",\"height\":" + std::to_string(height) +
          ",\"scale\":" + std::to_string(scale));
  }
  void OnPresentationTiming(uint64_t epoch, bool phased, uint64_t begin,
                            uint64_t interval, uint64_t budget) override {
    Event("native-frame-clock", ",\"epoch\":" + std::to_string(epoch) +
        ",\"phased\":" + (phased ? "true" : "false") +
        ",\"begin_us\":" + std::to_string(begin) + ",\"interval_us\":" + std::to_string(interval) +
        ",\"budget_us\":" + std::to_string(budget));
  }
  void OnFrame(CefRefPtr<AlloyGuestFrame> frame) override {
    if (frame->GetSurface()) return;
    AdmitDocument(frame->GetDocumentId());
    alloy::reference::Picture picture{frame, nullptr};
    if (gpu_mode_ && wayland_window_ && player_started_) {
      auto gpu = frame->GetGpuBuffer(); char forbidden;
      if (!gpu || gpu->GetAdapterDevice() != adapter_ || frame->ReadPixels(&forbidden, 1, 0)) {
        OnUnavailable(); return;
      }
      picture.identity = std::make_shared<alloy::reference::PictureIdentity>();
      picture.readback = [this](CefRefPtr<AlloyGuestFrame> value) { return gpu_reader_->Read(value); };
      picture.on_readback = [this](const alloy::reference::Picture& value) { Observed(value); };
      if (!interactive_) Event("frame-arrival", ",\"document\":" + std::to_string(frame->GetDocumentId()) +
          ",\"generation\":" + std::to_string(frame->GetGeneration()) +
          ",\"sequence\":" + std::to_string(frame->GetSequence()) +
          ",\"reference_us\":" + std::to_string(frame->GetReferenceTimeUs()));
      // The native presenter owns a separate lease immediately. Recorder
      // readback/encoding cannot block this SDK dispatch lane or native input.
      player_.Picture(picture);
      return;
    }
    if (gpu_mode_) {
      char forbidden;
      if (!frame->GetGpuBuffer() || frame->ReadPixels(&forbidden, 1, 0) != 0 ||
          !(picture.pixels = gpu_reader_->Read(frame))) { OnUnavailable(); return; }
    }
    player_.Picture(picture);
    if (!interactive_) Observed(picture);
  }
  void Observed(const alloy::reference::Picture& picture) {
    auto frame = picture.frame;
    const auto code = alloy::reference::Inspect(picture);
    if (picture.identity) picture.identity->Publish(alloy::reference::PictureCodeFields(code));
    Event("frame", ",\"gpu\":" + std::string(gpu_mode_ ? "true" : "false") +
          ",\"document\":" + std::to_string(frame->GetDocumentId()) +
          ",\"generation\":" + std::to_string(frame->GetGeneration()) +
          ",\"sequence\":" + std::to_string(frame->GetSequence()) +
          ",\"dropped\":" + std::to_string(frame->GetDroppedCount()) +
          ",\"capture_us\":" + std::to_string(frame->GetCaptureTimeUs()) +
          ",\"has_reference\":" + (frame->HasReferenceTime() ? "true" : "false") +
          ",\"reference_us\":" + std::to_string(frame->GetReferenceTimeUs()) +
          ",\"source_us\":" + std::to_string(frame->GetSourceTimeUs()) +
          ",\"ready_app_us\":" + std::to_string(picture.ready_app_us) +
          ",\"readback_ready_app_us\":" + std::to_string(picture.readback_ready_app_us) +
          alloy::reference::PictureCodeFields(code));
    std::lock_guard lock(mutex_); latest_ = std::make_shared<alloy::reference::Picture>(picture);
    if (retain_gpu_) {
      HeldFrame held{frame, Hash(picture.pixels->data(), picture.pixels->size())};
      gpu_presentation_.push_back(held); gpu_recorder_.push_back(held);
    }
  }
  void OnAudioPacket(CefRefPtr<AlloyGuestAudioPacket> packet) override {
    player_.Audio(packet);
    if (interactive_) return;
    std::vector<float> data(packet->GetByteSize() / sizeof(float));
    if (packet->ReadSamples(data.data(), packet->GetByteSize(), 0) != packet->GetByteSize()) {
      OnUnavailable(); return;
    }
    double square = 0; float peak = 0;
    for (float sample : data) { square += double(sample) * sample; peak = std::max(peak, std::abs(sample)); }
    Event("pcm", ",\"document\":" + std::to_string(packet->GetDocumentId()) +
          ",\"generation\":" + std::to_string(packet->GetGeneration()) +
          ",\"sequence\":" + std::to_string(packet->GetSequence()) +
          ",\"first_sample\":" + std::to_string(packet->GetFirstSample()) +
          ",\"reference_us\":" + std::to_string(packet->GetReferenceTimeUs()) +
          ",\"source_us\":" + std::to_string(packet->GetSourceTimeUs()) +
          ",\"dropped_frames\":" + std::to_string(packet->GetDroppedFrames()) +
          ",\"gap_us\":" + std::to_string(packet->GetGapTimeUs()) +
          ",\"rate\":" + std::to_string(packet->GetSampleRate()) +
          ",\"channels\":" + std::to_string(packet->GetChannels()) +
          ",\"layout\":" + std::to_string(packet->GetChannelLayout()) +
          ",\"frames\":" + std::to_string(packet->GetFrames()) +
          ",\"rms\":" + std::to_string(std::sqrt(square / data.size())) +
          ",\"peak\":" + std::to_string(peak));
    std::unique_lock lock(mutex_);
    if (retain_ && packet->GetDocumentId()) {
      presentation_.push_back({packet, Hash(data.data(), packet->GetByteSize())});
      recorder_.push_back(presentation_.back());
    }
    cv_.wait(lock, [this] { return !stall_media_; });
  }
  void OnStreamState(const CefString& state, uint64_t dropped) override {
    player_.SourceState(state.ToString());
    Event("audio-state", ",\"state\":" + Quote(state.ToString()) +
          ",\"dropped_frames\":" + std::to_string(dropped));
  }
  void OnClockSample(int64_t offset, uint64_t uncertainty, uint64_t generation) override {
    player_.Clock(offset, uncertainty, generation);
    if (generation) { std::lock_guard lock(mutex_); clock_offset_ = offset; clock_valid_ = true; }
    Event("clock", ",\"offset_us\":" + std::to_string(offset) +
          ",\"uncertainty_us\":" + std::to_string(uncertainty) +
          ",\"generation\":" + std::to_string(generation));
  }
  void OnUnavailable() override { Event("unavailable"); }
  void OnClosed() override { Event("extension-closed"); }
  void OnInteraction(CefRefPtr<AlloyGuestInteraction> value) override {
    if (interactive_) {
      auto details = value->GetDetails();
      if (value->GetKind() == "pointer" && value->GetOutcome() == "accepted" && details &&
          details->GetString("action") == "down" && details->GetInt("button") == 0) {
        std::lock_guard lock(mutex_);
        const int64_t app = static_cast<int64_t>(value->GetDispatchTimeUs()) - clock_offset_;
        if (clock_valid_ && app > 0) {
          last_dispatched_click_ = value->GetId(); last_dispatch_app_us_ = app;
        }
      }
      return;
    }
    auto details = CefValue::Create(); details->SetDictionary(value->GetDetails());
    Event("interaction", ",\"id\":" + std::to_string(value->GetId()) +
          ",\"capture_us\":" + std::to_string(value->GetAppCaptureTimeUs()) +
          ",\"dispatch_us\":" + std::to_string(value->GetDispatchTimeUs()) +
          ",\"kind\":" + Quote(value->GetKind().ToString()) +
          ",\"document\":" + std::to_string(value->GetDocumentId()) +
          ",\"generation\":" + std::to_string(value->GetGeneration()) +
          ",\"source\":" + Quote(value->GetSource().ToString()) +
          ",\"details\":" + CefWriteJSON(details, JSON_WRITER_DEFAULT).ToString() +
          ",\"outcome\":" + Quote(value->GetOutcome().ToString()));
  }
  void OnPopup(bool, const CefRect&, uint64_t) override {}
  void OnWindowOpen(CefRefPtr<AlloyGuestPopup> popup, const CefString&, const CefString&,
                      int, bool, const CefRect&) override { popup->Deny(); }
  void OnWindowRetired(uint64_t, const CefString&) override {}
  void OnCursor(int, CefRefPtr<CefBinaryValue>, int, int, int, int, double, uint64_t) override {}
  void OnImeBounds(const CefRange&, const std::vector<CefRect>&, uint64_t) override {}
  bool Command(const std::string& line) {
    std::istringstream input(line); std::string command; input >> command;
    CefRefPtr<AlloyGuestView> view;
    CefRefPtr<AlloyGuestStream> stream;
    CefRefPtr<AlloyGuestMedia> media;
    uint64_t document, geometry;
    {
      std::lock_guard lock(mutex_);
      view = view_; stream = stream_; media = media_; document = document_; geometry = geometry_;
    }
    if (command == "navigate") {
      std::string url; std::getline(input >> std::ws, url);
      const auto request = view ? view->Navigate(url) : 0;
      Event("navigate-queued", ",\"ok\":" + std::string(request ? "true" : "false") +
            ",\"request\":" + std::to_string(request));
    } else if (command == "record" || command == "interactive") {
      const bool interactive = command == "interactive";
      std::string path;
      uint64_t delay_us = 0;
      std::shared_ptr<InteractiveWindow> window;
      if (interactive) {
        std::string kind; input >> kind;
        std::getline(input >> std::ws, path);
        if (!wayland_window_ || player_started_ || (kind != "local" && kind != "url")) { Event("invalid-command"); return true; }
        window = std::make_shared<InteractiveWindow>();
        window->local_page = kind == "local";
        window->input = [this](const WindowInput& event) { return NativeInput(event); };
        window->dispatch_time = [this](uint64_t id) {
          std::lock_guard lock(mutex_);
          return id == last_dispatched_click_ ? last_dispatch_app_us_ : uint64_t{0};
        };
        window->draw = DrawClickTiming;
        interactive_ = true;
      } else { input >> path >> delay_us; }
      alloy::reference::Player::Timing timing;
      if (native_timing_) timing = [this](alloy::reference::Player::PresentationTiming value) {
        CefRefPtr<AlloyGuestStream> stream;
        { std::lock_guard lock(mutex_); stream = stream_; }
        const bool queued = stream && stream->ReportPresentationFeedback(value.document, value.generation,
            value.epoch, value.reference, value.ready, value.selected, value.submitted,
            value.latched, value.presented, value.refresh_ns, value.uncertainty);
        Event("presentation-timing-sample", ",\"queued\":" + std::string(queued ? "true" : "false") +
            ",\"epoch\":" + std::to_string(value.epoch) + ",\"reference_us\":" + std::to_string(value.reference) +
            ",\"ready_us\":" + std::to_string(value.ready) + ",\"selected_us\":" + std::to_string(value.selected) +
            ",\"submitted_us\":" + std::to_string(value.submitted) + ",\"latched_us\":" + std::to_string(value.latched) +
            ",\"presented_us\":" + std::to_string(value.presented) + ",\"uncertainty_us\":" + std::to_string(value.uncertainty));
      };
      bool ok = media && player_.Start(path, [media] { return media->GetAppTimeUs(); },
          [](std::string name, std::string fields) { Event(name, fields); }, delay_us, wayland_window_,
          std::move(timing), std::move(window));
      if (ok) { player_started_ = true; media->SynchronizeClock(); }
      Event(interactive ? "interactive-ready" : "recording", ",\"ok\":" + std::string(ok ? "true" : "false"));
    } else if (command == "recorder-delay") {
      unsigned value; input >> value;
      player_.RecorderDelay(value);
      Event("recorder-delay", ",\"milliseconds\":" + std::to_string(value));
    } else if (command == "configure") {
      int width, height; input >> width >> height;
      Event("configure-queued", ",\"ok\":" + std::string(stream && stream->Configure(width, height, 1, 60) ? "true" : "false"));
    } else if (command == "retain-gpu") {
      std::string value; input >> value;
      std::lock_guard lock(mutex_); retain_gpu_ = gpu_mode_ && value == "on";
      Event("retaining-gpu", ",\"on\":" + std::string(retain_gpu_ ? "true" : "false"));
    } else if (command == "release-gpu") {
      std::string which; input >> which;
      std::vector<HeldFrame> released;
      {
        std::lock_guard lock(mutex_);
        if (which == "presentation") released.swap(gpu_presentation_);
        else if (which == "recorder") released.swap(gpu_recorder_);
      }
      Event("released-gpu", ",\"references\":" + std::to_string(released.size()));
    } else if (command == "held-gpu") {
      std::vector<HeldFrame> frames;
      {
        std::lock_guard lock(mutex_);
        frames = gpu_presentation_; frames.insert(frames.end(), gpu_recorder_.begin(), gpu_recorder_.end());
      }
      for (const auto& held : frames) {
        // Reimport and reread actual native storage, never the cached snapshot.
        auto pixels = gpu_reader_->Read(held.frame);
        Event("held-gpu", ",\"sequence\":" + std::to_string(held.frame->GetSequence()) +
            ",\"generation\":" + std::to_string(held.frame->GetGeneration()) +
            ",\"expected\":" + std::to_string(held.hash) + ",\"actual\":" +
            std::to_string(pixels ? Hash(pixels->data(), pixels->size()) : 0));
      }
      Event("held-gpu-complete", ",\"references\":" + std::to_string(frames.size()));
    } else if (command == "clock") {
      Event("clock-queued", ",\"ok\":" + std::string(media && media->SynchronizeClock() ? "true" : "false"));
    } else if (command == "click" || command == "right-click") {
      int x, y; input >> x >> y;
      if (stream && media) {
        const auto capture = media->GetAppTimeUs();
        const int button = command == "right-click" ? 2 : 0;
        stream->SendFocus("app", document, geometry, true, capture);
        auto id = stream->SendPointer("app", document, geometry, 0, x, y, "down", button, 1, 0, capture);
        stream->SendPointer("app", document, geometry, 0, x, y, "up", button, 1, 0, media->GetAppTimeUs());
        Event("click-queued", ",\"id\":" + std::to_string(id) + ",\"capture_us\":" + std::to_string(capture));
      }
    } else if (command == "wheel") {
      int x, y, dx, dy; input >> x >> y >> dx >> dy;
      if (stream && media) {
        const auto capture = media->GetAppTimeUs();
        const auto id = stream->SendWheel("app", document, geometry, 0, x, y, dx, dy, 0, capture);
        Event("wheel-queued", ",\"id\":" + std::to_string(id) + ",\"capture_us\":" + std::to_string(capture));
      }
    } else if (command == "retain") {
      std::string value; input >> value;
      std::lock_guard lock(mutex_); retain_ = value == "on";
      Event("retaining", ",\"on\":" + std::string(retain_ ? "true" : "false"));
    } else if (command == "stall-media") {
      std::string value; input >> value;
      { std::lock_guard lock(mutex_); stall_media_ = value == "on"; }
      cv_.notify_all();
      Event("stalling", ",\"on\":" + std::string(value == "on" ? "true" : "false"));
    } else if (command == "release") {
      std::string which; input >> which;
      std::vector<Held> released;
      {
        std::lock_guard lock(mutex_);
        if (which == "presentation") released.swap(presentation_);
        else if (which == "recorder") released.swap(recorder_);
      }
      Event("released", ",\"references\":" + std::to_string(released.size()));
    } else if (command == "held") {
      std::lock_guard lock(mutex_);
      for (const auto& group : {&presentation_, &recorder_}) for (const auto& item : *group) {
        std::vector<float> data(item.packet->GetByteSize() / 4);
        item.packet->ReadSamples(data.data(), item.packet->GetByteSize(), 0);
        Event("held-pcm", ",\"sequence\":" + std::to_string(item.packet->GetSequence()) +
              ",\"expected\":" + std::to_string(item.hash) +
              ",\"actual\":" + std::to_string(Hash(data.data(), item.packet->GetByteSize())));
      }
      Event("held-complete", ",\"references\":" + std::to_string(presentation_.size() + recorder_.size()));
    } else if (command == "snapshot") {
      std::string path; input >> path;
      std::shared_ptr<const alloy::reference::Picture> frame;
      { std::lock_guard lock(mutex_); frame = latest_; }
      if (frame) {
        std::vector<uint8_t> pixels(frame->GetByteSize());
        auto count = frame->ReadPixels(pixels.data(), pixels.size(), 0);
        std::ofstream file(path, std::ios::binary); file.write(reinterpret_cast<char*>(pixels.data()), count);
        file.close();
        Event("snapshot", ",\"ok\":" + std::string(file.good() && count == pixels.size() ? "true" : "false") +
              ",\"bytes\":" + std::to_string(count) +
              ",\"width\":" + std::to_string(frame->GetWidth()) + ",\"height\":" + std::to_string(frame->GetHeight()));
      }
    } else if (command == "close") {
      CefRefPtr<AlloyGuestSession> session;
      { std::lock_guard lock(mutex_); session = session_; }
      if (session) session->Close();
      Event("close-queued");
    } else if (command == "quit") return false;
    else Event("invalid-command");
    return true;
  }
  bool Finish() {
    CefRefPtr<AlloyGuestSession> session;
    { std::lock_guard lock(mutex_); session = session_; latest_ = nullptr; retain_ = false; stall_media_ = false; }
    cv_.notify_all();
    if (session) session->Close();
    bool ok;
    { std::unique_lock lock(mutex_); cv_.wait(lock, [this] { return closed_; }); ok = !failed_; }
    if (player_started_) ok = player_.Finish() && ok;
    return ok;
  }
 private:
  uint64_t NativeInput(const WindowInput& event) {
    if (event.kind == WindowInput::kKeymap) { keyboard_.Keymap(event.fd, event.code); return 0; }
    if (event.kind == WindowInput::kModifiers) { keyboard_.Modifiers(event); return 0; }
    CefRefPtr<AlloyGuestStream> stream;
    { std::lock_guard lock(mutex_); stream = stream_; }
    if (!stream) return 0;
    switch (event.kind) {
      case WindowInput::kFocus:
        if (!event.state && buttons_) {
          buttons_ = 0;
          stream->SendCaptureLost("wayland", event.document, event.generation, event.captured);
        }
        return stream->SendFocus("wayland", event.document, event.generation, event.state, event.captured);
      case WindowInput::kMove: case WindowInput::kLeave: case WindowInput::kButton: {
        int button = 0;
        const char* action = event.kind == WindowInput::kMove ? "move" : "leave";
        if (event.kind == WindowInput::kButton) {
          uint32_t flag = EVENTFLAG_LEFT_MOUSE_BUTTON;
          if (event.code == BTN_MIDDLE) { button = 1; flag = EVENTFLAG_MIDDLE_MOUSE_BUTTON; }
          else if (event.code == BTN_RIGHT) { button = 2; flag = EVENTFLAG_RIGHT_MOUSE_BUTTON; }
          else if (event.code != BTN_LEFT) return 0;
          if (event.state) buttons_ |= flag;
          else buttons_ &= ~flag;
          action = event.state ? "down" : "up";
        }
        return stream->SendPointer("wayland", event.document, event.generation, 0, event.x, event.y,
            action, button, 1, buttons_ | keyboard_.Flags(), event.captured);
      }
      case WindowInput::kWheel:
        return stream->SendWheel("wayland", event.document, event.generation, 0, event.x, event.y,
            event.dx, event.dy, buttons_ | keyboard_.Flags(), event.captured);
      case WindowInput::kKey: return keyboard_.Send(stream, event);
      default: return 0;
    }
  }
  struct Held { CefRefPtr<AlloyGuestAudioPacket> packet; uint64_t hash; };
  struct HeldFrame { CefRefPtr<AlloyGuestFrame> frame; uint64_t hash; };
  std::mutex mutex_;
  std::condition_variable cv_;
  bool closed_ = false, failed_ = false, retain_ = false;
  bool stall_media_ = false;
  std::atomic<bool> player_started_{false};
  std::atomic<bool> interactive_{false};
  Keyboard keyboard_;
  uint32_t buttons_ = 0;
  int64_t clock_offset_ = 0;
  uint64_t last_dispatched_click_ = 0, last_dispatch_app_us_ = 0;
  bool clock_valid_ = false;
  bool wayland_window_ = false;
  bool native_timing_ = false;
    bool gpu_mode_ = false, retain_gpu_ = false;
    uint64_t adapter_ = 0;
  std::unique_ptr<alloy::reference::GpuReader> gpu_reader_;
  std::vector<HeldFrame> gpu_presentation_, gpu_recorder_;
  alloy::reference::Player player_;
  uint64_t document_ = 0, geometry_ = 0;
  CefRefPtr<AlloyGuestSession> session_;
  CefRefPtr<AlloyGuestView> view_;
  CefRefPtr<AlloyGuestStream> stream_;
  CefRefPtr<AlloyGuestMedia> media_;
  std::shared_ptr<const alloy::reference::Picture> latest_;
  std::vector<Held> presentation_, recorder_;
  IMPLEMENT_REFCOUNTING(Consumer);
};
}  // namespace
int main(int argc, char** argv) {
  std::signal(SIGPIPE, SIG_IGN);
  const char* hash = cef_api_hash(CEF_API_VERSION, 0);
  if (!hash || std::strcmp(hash, CEF_API_HASH_PLATFORM)) return 125;
  bool developmental = false;
  bool window = false;
  bool native_timing = false;
  std::string node, display;
  for (int i = 1; i < argc; ++i) {
    const std::string argument = argv[i];
    if (argument == "--developmental-unavailable") developmental = true;
    else if (argument == "--wayland-window") window = true;
    else if (argument == "--native-frame-timing") native_timing = true;
    else if (argument == "--gpu-adapter" && i + 1 < argc) node = argv[++i];
    else if (argument == "--gpu-display" && i + 1 < argc) display = argv[++i];
    else return 2;
  }
  if (node.empty() != display.empty()) return 2;
  CefRefPtr<Consumer> consumer = new Consumer;
  if (!consumer->Start(developmental, node, display, window, native_timing)) return 1;
  std::string line;
  while (std::getline(std::cin, line) && consumer->Command(line)) {}
  if (!consumer->Finish()) return 1;
  Event("finished");
  return 0;
}
