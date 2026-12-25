// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Reference app/test consumer. Uses only the translated Alloy public SDK.
#include "include/alloy/alloy_guest_session.h"
#include "include/cef_api_hash.h"
#include "include/cef_parser.h"
#include "brave/alloy/guest/media/overlay_audio_gap.h"
#include "brave/alloy/guest/media/reference_player.h"
#include "brave/alloy/guest/media/reference_picture_admission.h"
#include "brave/alloy/guest/media/reference_clipboard.h"
#include "brave/alloy/guest/media/reference_commands.h"
#include "brave/alloy/guest/media/reference_event_log.h"
#include "brave/alloy/guest/media/reference_receipts.h"
#include "brave/alloy/guest/media/reference_input.h"
#include <cairo/cairo.h>
#include <linux/input-event-codes.h>
#include <csignal>
#include <algorithm>
#include <atomic>
#include <sys/stat.h>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <condition_variable>
#include <cstdio>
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
using alloy::reference::ReferenceEventLog;
ReferenceEventLog* event_log = nullptr;  // Main owns it for the consumer's lifetime.
using alloy::reference::ReferenceReceipts;
ReferenceReceipts* grading_receipts = nullptr;
std::string Quote(const std::string& text) {
  std::ostringstream out; out << '"';
  for (unsigned char c : text) {
    if (c == '\\' || c == '"') out << '\\' << c;
    else if (c < 32) out << "\\u" << std::hex << std::setw(4) << std::setfill('0') << int(c);
    else out << c;
  }
  out << '"'; return out.str();
}
std::string GradingProtectionLimits(const CefString& limits) {
  // Keep only the render grant proof consumed by the grader. The full SDK
  // report is a diagnostic and does not fit in a fixed-size receipt slot.
  auto value = CefParseJSON(limits, JSON_PARSER_RFC);
  if (!value || value->GetType() != VTYPE_DICTIONARY) return "{}";
  auto dictionary = value->GetDictionary();
  return "{\"requested_render_node\":" + Quote(dictionary->GetString("requested_render_node").ToString()) +
      ",\"render_device_exception\":" + Quote(dictionary->GetString("render_device_exception").ToString()) + "}";
}
std::string EventLine(const std::string& name, const std::string& fields = {}) {
  return "GUEST_MEDIA_EVENT {\"event\":" + Quote(name) + ",\"thread\":" +
      std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id())) + fields + "}\n";
}
std::string LogDropReceipt(size_t dropped) {
  return EventLine("log-receipt", ",\"log_dropped\":" + std::to_string(dropped));
}
void Diagnostic(const std::string& name, const std::string& fields = {}) {
  event_log->Post(EventLine(name, fields));
}
void GradingReceipt(const std::string& name, const std::string& fields = {}) {
  if (grading_receipts) grading_receipts->Post("{\"event\":" + Quote(name) + fields + "}");
  else Diagnostic(name, fields);  // Legacy reference drivers, not Ark grading.
}
void PlayerReport(const std::string& name, const std::string& fields) {
  // Wayland's coverage, visibility and input observations, plus Player's
  // control outcomes. Other reports are entirely diagnostic.
  if (name == "window-configure" || name == "window-end" || name == "display-error" ||
      name == "presentation-clock" || name == "output-mode" || name == "output-removed" ||
      name == "surface-commit" || name == "frame-callback" || name == "presentation-feedback" ||
      name == "presentation-discarded" || name == "feedback-pending" || name == "output-unavailable" ||
      name == "player-error" || name == "recorder-gap" || name == "recorder-timestamp-gap") {
    GradingReceipt(name, fields);
  } else {
    Diagnostic(name, fields);
  }
}
uint64_t Hash(const void* data, size_t bytes) {
  uint64_t hash = 1469598103934665603ULL;
  for (size_t i = 0; i < bytes; ++i) hash = (hash ^ static_cast<const uint8_t*>(data)[i]) * 1099511628211ULL;
  return hash;
}
using alloy::reference::InteractiveWindow;
using alloy::reference::ReadNumericOperands;
using alloy::reference::WindowInput;
bool ParseReceiptCapacity(std::string_view operand, uint64_t& capacity) {
  uint64_t value = 0;
  const auto end = operand.data() + operand.size();
  const auto [next, error] = std::from_chars(operand.data(), end, value);
  if (error != std::errc{} || next != end || !value) return false;
  capacity = value;
  return true;
}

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
                       public AlloyGuestStreamHandler, public AlloyGuestMediaHandler,
                       public AlloyGuestIntegrationHandler, public AlloyGuestAccessibilityHandler {
 public:
  bool Start(bool developmental, const std::string& node, const std::string& display, bool window,
             bool native_timing, bool display_only, bool overlay) {
    display_only_ = display_only;
    wayland_window_ = window;
    native_timing_ = native_timing;
    overlay_ = overlay;
    const std::string protection = developmental ? "unavailable" : "data-writes-denied";
    auto settings = node.empty()
        ? AlloyCreateGuestSettings("memory", "keep", protection, developmental, "")
        : AlloyCreateGuestGpuSettings("memory", "keep", protection, developmental, "", node, display, true);
    requested_adapter_ = node;
    auto session = AlloyStartGuestSession(settings, this);
    if (!session) return false;
    std::lock_guard lock(mutex_); if (!session_) session_ = session;
    return true;
  }
  void OnPrepared(CefRefPtr<AlloyGuestSession> session, CefRefPtr<AlloyGuestProtection> report,
                    CefRefPtr<AlloyGuestCapabilities> caps) override {
    const bool gpu_pictures = caps->IsAvailable("gpu_pictures");
    const bool gpu_mode = !requested_adapter_.empty() && gpu_pictures;
    if (gpu_mode) {
      struct stat device{};
      if (stat(requested_adapter_.c_str(), &device) || !S_ISCHR(device.st_mode)) {
        OnUnavailable();
        session->Terminate();
        return;
      }
      adapter_ = device.st_rdev;
      gpu_reader_ = std::make_unique<alloy::reference::GpuReader>(requested_adapter_);
    }
    { std::lock_guard lock(mutex_); session_ = session; gpu_mode_ = gpu_mode; }
    const auto fields = ",\"media\":" + std::string(caps->IsAvailable("media") ? "true" : "false") +
          ",\"gpu_pictures\":" + (gpu_pictures ? "true" : "false") +
          ",\"protection\":" + Quote(report->GetFilesystem().ToString());
    const auto limits = report->GetLimits();
    Diagnostic("prepared", fields + ",\"limits\":" + Quote(limits.ToString()));
    if (grading_receipts)
      GradingReceipt("prepared", fields + ",\"limits\":" + Quote(GradingProtectionLimits(limits)));
    session->Accept();
  }
  void OnStateChanged(CefRefPtr<AlloyGuestSession> session, const CefString& state) override {
    Diagnostic("state", ",\"state\":" + Quote(state.ToString()));
    if (state == "ACTIVE")
      session->CreateView(overlay_ ? 640 : 1920, overlay_ ? 480 : 1080, this);
  }
  void OnClosed(CefRefPtr<AlloyGuestSession>, const CefString& reason) override {
    GradingReceipt("closed", ",\"reason\":" + Quote(reason.ToString()));
    std::lock_guard lock(mutex_);
    closed_ = true; failed_ = reason != "closed";
    RetireInputLocked();
    session_ = nullptr; view_ = nullptr; stream_ = nullptr; media_ = nullptr; menu_ = nullptr;
    cv_.notify_all();
  }
  void OnReady(CefRefPtr<AlloyGuestView> view) override {
    auto stream = view->GetStream(); auto media = view->GetMedia();
    {
      std::lock_guard lock(mutex_); view_ = view; stream_ = stream; media_ = media;
    }
    bool audio = media && media->Start(this, 48000, CEF_CHANNEL_LAYOUT_STEREO, 480, 64, 1024 * 1024);
    constexpr auto picture_slots = alloy::reference::kReferencePicturePoolSlots;
    bool picture = stream && stream->Start(this, picture_slots, 1920ULL * 1080 * 4 * picture_slots);
    Diagnostic("start-queued", ",\"audio\":" + std::string(audio ? "true" : "false") +
          ",\"picture\":" + (picture ? "true" : "false"));
    if (picture) stream->Configure(overlay_ ? 640 : 1920, overlay_ ? 480 : 1080, 1, 60);
    if (audio) media->SynchronizeClock();
    if (overlay_) {
      auto integration = view->GetIntegration();
      auto ax = view->GetAccessibility();
      if (!audio || !picture || !integration || !integration->Start(this) || !ax || !ax->Start(this))
        OnUnavailable();
      else
        Diagnostic("overlay-ready", ",\"view\":" + std::to_string(view->GetId()));
    }
  }
  void OnTitleChanged(CefRefPtr<AlloyGuestView>, uint64_t document, const CefString& title) override {
    AdmitDocument(document);
    if (interactive_) return;
    GradingReceipt("title", ",\"document\":" + std::to_string(document) + ",\"title\":" + Quote(title.ToString()));
  }
  void OnNavigationComplete(CefRefPtr<AlloyGuestView>, uint64_t request,
                            uint64_t document, int status) override {
    GradingReceipt("load", ",\"request\":" + std::to_string(request) +
          ",\"document\":" + std::to_string(document) + ",\"status\":" + std::to_string(status));
  }
  void OnNavigationStateChanged(CefRefPtr<AlloyGuestView>, const CefString&,
                                bool, bool, bool) override {}
  void AdmitDocument(uint64_t document) {
    // A terminal navigation outcome need not represent an admitted document.
    // Like the stream reference consumer, track ownership from live delivery.
    if (!document) return;
    std::lock_guard lock(mutex_);
    if (document != document_) RetireInputLocked();
    document_ = document;
  }
  void OnClosed(CefRefPtr<AlloyGuestView>, const CefString& reason) override {
    { std::lock_guard lock(mutex_); RetireInputLocked(); }
    Diagnostic("view-closed", ",\"reason\":" + Quote(reason.ToString()));
  }
  void OnConfigured(uint64_t generation, int width, int height, double scale) override {
    {
      std::lock_guard lock(mutex_);
      if (generation != geometry_) RetireInputLocked();
      geometry_ = generation;
      configured_geometry_ = alloy::reference::WindowGeometry{width, height, scale};
    }
    GradingReceipt("configured", ",\"generation\":" + std::to_string(generation) +
          ",\"width\":" + std::to_string(width) + ",\"height\":" + std::to_string(height) +
          ",\"scale\":" + std::to_string(scale));
  }
  void OnPresentationTiming(uint64_t epoch, bool phased, uint64_t begin,
                            uint64_t interval, uint64_t budget) override {
    Diagnostic("native-frame-clock", ",\"epoch\":" + std::to_string(epoch) +
        ",\"phased\":" + (phased ? "true" : "false") +
        ",\"begin_us\":" + std::to_string(begin) + ",\"interval_us\":" + std::to_string(interval) +
        ",\"budget_us\":" + std::to_string(budget));
  }
  void OnFrame(CefRefPtr<AlloyGuestFrame> frame) override {
    if (frame->GetSurface()) return;
    AdmitDocument(frame->GetDocumentId());
    alloy::reference::Picture picture{frame, nullptr};
    {
      std::lock_guard lock(mutex_);
      if (frame->GetGeneration() == geometry_) picture.geometry = configured_geometry_;
      if (interactive_ && !input_target_ && stream_ && picture.geometry &&
          frame->GetDocumentId() == document_) {
        input_target_ = AlloyCreateGuestInputTarget(stream_, frame);
      }
    }
    auto gpu = frame->GetGpuBuffer();
    if (gpu) {
      char forbidden;
      if (!gpu_reader_ || gpu->GetAdapterDevice() != adapter_ || frame->ReadPixels(&forbidden, 1, 0)) {
        OnUnavailable(); return;
      }
    }
    if ((gpu || display_only_) && wayland_window_ && player_started_) {
      if (!display_only_) {
        picture.identity = std::make_shared<alloy::reference::PictureIdentity>();
        picture.gpu_reader = gpu_reader_.get();
        picture.on_readback = [this](const alloy::reference::Picture& value) { Observed(value); };
      }
      if (!interactive_) GradingReceipt("frame-arrival", ",\"document\":" + std::to_string(frame->GetDocumentId()) +
          ",\"generation\":" + std::to_string(frame->GetGeneration()) +
          ",\"sequence\":" + std::to_string(frame->GetSequence()) +
          ",\"reference_us\":" + std::to_string(frame->GetReferenceTimeUs()));
      // The native presenter owns a separate lease immediately. Recorder
      // readback/encoding cannot block this SDK dispatch lane or native input.
      player_.Picture(picture);
      return;
    }
    if (display_only_) return;  // No startup identity readback before the window exists.
    if (gpu && !(picture.pixels = gpu_reader_->Read(frame))) { OnUnavailable(); return; }
    player_.Picture(picture);
    if (!interactive_) Observed(picture);
  }
  void Observed(const alloy::reference::Picture& picture) {
    auto frame = picture.frame;
    const auto code = alloy::reference::Inspect(picture);
    if (picture.identity) picture.identity->Publish(alloy::reference::PictureCodeFields(code));
    GradingReceipt("frame", ",\"gpu\":" + std::string(frame->GetGpuBuffer() ? "true" : "false") +
          ",\"view\":" + std::to_string(frame->GetViewId()) +
          ",\"surface\":" + std::to_string(frame->GetSurface()) +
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
    if (retain_gpu_ && frame->GetGpuBuffer()) {
      HeldFrame held{frame, Hash(picture.pixels->data(), picture.pixels->size())};
      gpu_presentation_.push_back(held); gpu_recorder_.push_back(held);
    }
  }
  void OnAudioPacket(CefRefPtr<AlloyGuestAudioPacket> packet) override {
    bool omit = false;
    if (overlay_ && packet->GetDocumentId()) {
      std::lock_guard lock(mutex_);
      omit = overlay_gap_.ShouldOmit();
    }
    if (!omit) player_.Audio(packet);
    else Diagnostic("overlay-audio-gap", ",\"view\":" + std::to_string(packet->GetViewId()) +
          ",\"document\":" + std::to_string(packet->GetDocumentId()) +
          ",\"sequence\":" + std::to_string(packet->GetSequence()) +
          ",\"reference_us\":" + std::to_string(packet->GetReferenceTimeUs()) +
          ",\"frames\":" + std::to_string(packet->GetFrames()));
    if (interactive_) return;
    std::vector<float> data(packet->GetByteSize() / sizeof(float));
    if (packet->ReadSamples(data.data(), packet->GetByteSize(), 0) != packet->GetByteSize()) {
      OnUnavailable(); return;
    }
    double square = 0; float peak = 0;
    for (float sample : data) { square += double(sample) * sample; peak = std::max(peak, std::abs(sample)); }
    GradingReceipt("pcm", ",\"document\":" + std::to_string(packet->GetDocumentId()) +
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
    GradingReceipt("audio-state", ",\"state\":" + Quote(state.ToString()) +
          ",\"dropped_frames\":" + std::to_string(dropped));
  }
  void OnClockSample(int64_t offset, uint64_t uncertainty, uint64_t generation) override {
    player_.Clock(offset, uncertainty, generation);
    if (generation) { std::lock_guard lock(mutex_); clock_offset_ = offset; clock_valid_ = true; }
    GradingReceipt("clock", ",\"offset_us\":" + std::to_string(offset) +
          ",\"uncertainty_us\":" + std::to_string(uncertainty) +
          ",\"generation\":" + std::to_string(generation));
  }
  void OnUnavailable() override { GradingReceipt("unavailable"); }
  void OnClosed() override { Diagnostic("extension-closed"); }
  void OnInteraction(CefRefPtr<AlloyGuestInteraction> value) override {
    if (interactive_) {
      if (value->GetKind() == "clipboard-write-outcome")
        Diagnostic("clipboard-write-result", ",\"outcome\":" + Quote(value->GetOutcome().ToString()));
      auto details = value->GetDetails();
      if (value->GetKind() == "pointer" && value->GetOutcome() == "accepted" && details &&
          details->GetString("action") == "down" && details->GetInt("button") == 0) {
        std::lock_guard lock(mutex_);
        const int64_t app = static_cast<int64_t>(value->GetDispatchTimeUs()) - clock_offset_;
        click_receipts_.Accepted(value->GetId(), value->GetDocumentId(),
                                 clock_valid_ && app > 0 ? app : 0);
      }
      return;
    }
    auto details = CefValue::Create(); details->SetDictionary(value->GetDetails());
    GradingReceipt("interaction", ",\"id\":" + std::to_string(value->GetId()) +
          ",\"capture_us\":" + std::to_string(value->GetAppCaptureTimeUs()) +
          ",\"dispatch_us\":" + std::to_string(value->GetDispatchTimeUs()) +
          ",\"kind\":" + Quote(value->GetKind().ToString()) +
          ",\"view\":" + std::to_string(value->GetViewId()) +
          ",\"document\":" + std::to_string(value->GetDocumentId()) +
          ",\"generation\":" + std::to_string(value->GetGeneration()) +
          ",\"surface\":" + std::to_string(value->GetSurface()) +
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
  void OnUpdate(CefRefPtr<CefDictionaryValue> update) override {
    auto value = CefValue::Create();
    value->SetDictionary(update);
    Diagnostic("overlay-ax", ",\"update\":" + CefWriteJSON(value, JSON_WRITER_DEFAULT).ToString());
  }
  void OnMenuRequest(CefRefPtr<AlloyGuestMenuRequest> menu) override {
    { std::lock_guard lock(mutex_); menu_ = menu; }
    auto items = CefValue::Create();
    items->SetList(menu->GetItems());
    Diagnostic("overlay-menu", ",\"request\":" + std::to_string(menu->GetId()) +
          ",\"x\":" + std::to_string(menu->GetX()) + ",\"y\":" + std::to_string(menu->GetY()) +
          ",\"items\":" + CefWriteJSON(items, JSON_WRITER_DEFAULT).ToString());
  }
  void OnRequestEnded(uint64_t id, const CefString& reason) override {
    { std::lock_guard lock(mutex_); if (menu_ && menu_->GetId() == id) menu_ = nullptr; }
    Diagnostic("overlay-request-ended", ",\"request\":" + std::to_string(id) +
          ",\"reason\":" + Quote(reason.ToString()));
  }
  void OnDownloadProgress(const CefString&, const CefString&, int64_t, int64_t) override {}
  void OnFileSelection(CefRefPtr<AlloyGuestFileSelection> request) override { request->Deny(); }
  void OnClipboardRequest(CefRefPtr<AlloyGuestClipboardRequest> request) override { request->Deny(); }
  void OnDragRequest(CefRefPtr<AlloyGuestDragRequest> request) override {
    request->Finish(0, 0, 0, "app", 0);
  }
  void OnFullscreenRequest(CefRefPtr<AlloyGuestFullscreenRequest> request) override {
    request->Decide(false, "app", 0);
  }
  void OnFullscreenChanged(uint64_t, uint64_t, bool) override {}
  void OnDragOperationChanged(int, uint64_t) override {}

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
    if (command == "overlay" && overlay_) {
      std::string payload;
      std::getline(input >> std::ws, payload);
      auto value = CefParseJSON(payload, JSON_PARSER_RFC);
      auto data = value ? value->GetDictionary() : nullptr;
      if (!data || !view || !stream || !media) GradingReceipt("invalid-command");
      else OverlayCommand(data, view, stream, document, geometry, media->GetAppTimeUs());
    } else if (command == "navigate") {
      std::string url; std::getline(input >> std::ws, url);
      const auto request = view ? view->Navigate(url) : 0;
      Diagnostic("navigate-queued", ",\"ok\":" + std::string(request ? "true" : "false") +
            ",\"request\":" + std::to_string(request));
    } else if (command == "record" || command == "play-display" || command == "interactive") {
      if ((command == "play-display") != display_only_) { GradingReceipt("invalid-command"); return true; }
      const bool interactive = command == "interactive";
      std::string path;
      uint64_t delay_us = 0;
      std::shared_ptr<InteractiveWindow> window;
      if (interactive) {
        std::string kind; input >> kind;
        std::getline(input >> std::ws, path);
        if (!wayland_window_ || display_only_ || player_started_ || (kind != "local" && kind != "url")) { GradingReceipt("invalid-command"); return true; }
        window = std::make_shared<InteractiveWindow>();
        window->local_page = kind == "local";
        if (view) window->clipboard = alloy::reference::StartReferenceClipboard(view->GetIntegration());
        if (!window->clipboard) Diagnostic("clipboard-unavailable");
        window->input = [this](const WindowInput& event) { return NativeInput(event); };
        window->repeat_deadline = [this] { return input_seat_ ? input_seat_->GetRepeatDeadlineUs() : 0; };
        window->click_receipt = [this](uint64_t id, uint64_t document) {
          std::lock_guard lock(mutex_);
          return click_receipts_.Lookup(id, document);
        };
        window->draw = DrawClickTiming;
      } else {
        input >> path >> delay_us;
        if (delay_us) {
          GradingReceipt("invalid-command", ",\"reason\":\"audio delay is no longer supported; live A/V is graded on actual presentation and playback\"");
          return true;
        }
      }
      alloy::reference::Player::Timing timing;
      if (native_timing_) timing = [this](alloy::reference::Player::PresentationTiming value) {
        CefRefPtr<AlloyGuestStream> stream;
        { std::lock_guard lock(mutex_); stream = stream_; }
        const bool queued = stream && stream->ReportPresentationFeedback(value.document, value.generation,
            value.epoch, value.reference, value.ready, value.selected, value.submitted,
            value.latched, value.presented, value.refresh_ns, value.uncertainty);
        Diagnostic("presentation-timing-sample", ",\"queued\":" + std::string(queued ? "true" : "false") +
            ",\"epoch\":" + std::to_string(value.epoch) + ",\"reference_us\":" + std::to_string(value.reference) +
            ",\"ready_us\":" + std::to_string(value.ready) + ",\"selected_us\":" + std::to_string(value.selected) +
            ",\"submitted_us\":" + std::to_string(value.submitted) + ",\"latched_us\":" + std::to_string(value.latched) +
            ",\"presented_us\":" + std::to_string(value.presented) + ",\"uncertainty_us\":" + std::to_string(value.uncertainty));
      };
      const bool ok = alloy::reference::StartReportedPlayback(interactive_, interactive, [&] {
        return media && player_.Start(path, [media] { return media->GetAppTimeUs(); },
            PlayerReport, wayland_window_,
            std::move(timing), std::move(window), [this](alloy::reference::WindowGeometry geometry) {
              CefRefPtr<AlloyGuestStream> stream;
              { std::lock_guard lock(mutex_); stream = stream_; }
              return !stream || stream->Configure(geometry.width, geometry.height, geometry.scale, 60);
             }, display_only_,
             (grading_receipts || overlay_) ? alloy::reference::Player::Report(GradingReceipt) : nullptr);
      });
      if (ok) { player_started_ = true; media->SynchronizeClock(); }
      GradingReceipt(interactive ? "interactive-ready" : display_only_ ? "display-ready" : "recording",
            ",\"ok\":" + std::string(ok ? "true" : "false"));
    } else if (command == "recorder-delay") {
      unsigned value = 0;
      if (!ReadNumericOperands(input, value)) { GradingReceipt("invalid-command"); return true; }
      player_.RecorderDelay(value);
      Diagnostic("recorder-delay", ",\"milliseconds\":" + std::to_string(value));
    } else if (command == "configure") {
      int width = 0, height = 0;
      if (!ReadNumericOperands(input, width, height)) { GradingReceipt("invalid-command"); return true; }
      Diagnostic("configure-queued", ",\"ok\":" + std::string(stream && stream->Configure(width, height, 1, 60) ? "true" : "false"));
    } else if (command == "retain-gpu") {
      std::string value; input >> value;
      std::lock_guard lock(mutex_); retain_gpu_ = gpu_mode_ && value == "on";
      Diagnostic("retaining-gpu", ",\"on\":" + std::string(retain_gpu_ ? "true" : "false"));
    } else if (command == "release-gpu") {
      std::string which; input >> which;
      std::vector<HeldFrame> released;
      {
        std::lock_guard lock(mutex_);
        if (which == "presentation") released.swap(gpu_presentation_);
        else if (which == "recorder") released.swap(gpu_recorder_);
      }
      Diagnostic("released-gpu", ",\"references\":" + std::to_string(released.size()));
    } else if (command == "held-gpu") {
      std::vector<HeldFrame> frames;
      {
        std::lock_guard lock(mutex_);
        frames = gpu_presentation_; frames.insert(frames.end(), gpu_recorder_.begin(), gpu_recorder_.end());
      }
      for (const auto& held : frames) {
        // Reimport and reread actual native storage, never the cached snapshot.
        auto pixels = gpu_reader_->Read(held.frame);
        Diagnostic("held-gpu", ",\"sequence\":" + std::to_string(held.frame->GetSequence()) +
            ",\"generation\":" + std::to_string(held.frame->GetGeneration()) +
            ",\"expected\":" + std::to_string(held.hash) + ",\"actual\":" +
            std::to_string(pixels ? Hash(pixels->data(), pixels->size()) : 0));
      }
      Diagnostic("held-gpu-complete", ",\"references\":" + std::to_string(frames.size()));
    } else if (command == "clock") {
      Diagnostic("clock-queued", ",\"ok\":" + std::string(media && media->SynchronizeClock() ? "true" : "false"));
    } else if (command == "click" || command == "right-click") {
      int x = 0, y = 0;
      if (!ReadNumericOperands(input, x, y)) { GradingReceipt("invalid-command"); return true; }
      if (stream && media) {
        const auto capture = media->GetAppTimeUs();
        const int button = command == "right-click" ? 2 : 0;
        stream->SendFocus("app", document, geometry, true, capture);
        auto id = stream->SendPointer("app", document, geometry, 0, x, y, "down", button, 1, 0, capture);
        stream->SendPointer("app", document, geometry, 0, x, y, "up", button, 1, 0, media->GetAppTimeUs());
        GradingReceipt("click-queued", ",\"id\":" + std::to_string(id) + ",\"capture_us\":" + std::to_string(capture));
      }
    } else if (command == "wheel") {
      int x = 0, y = 0, dx = 0, dy = 0;
      if (!ReadNumericOperands(input, x, y, dx, dy)) { GradingReceipt("invalid-command"); return true; }
      if (stream && media) {
        const auto capture = media->GetAppTimeUs();
        const auto id = stream->SendWheel("app", document, geometry, 0, x, y, dx, dy, 0, capture);
        Diagnostic("wheel-queued", ",\"id\":" + std::to_string(id) + ",\"capture_us\":" + std::to_string(capture));
      }
    } else if (command == "retain") {
      std::string value; input >> value;
      std::lock_guard lock(mutex_); retain_ = value == "on";
      Diagnostic("retaining", ",\"on\":" + std::string(retain_ ? "true" : "false"));
    } else if (command == "test-stall-live-intake") {
      unsigned value = 0;
      if (!ReadNumericOperands(input, value) || !value || !player_.StallLiveIntakeForTest(value))
        GradingReceipt("invalid-command");
    } else if (command == "stall-media") {
      std::string value; input >> value;
      { std::lock_guard lock(mutex_); stall_media_ = value == "on"; }
      cv_.notify_all();
      Diagnostic("stalling", ",\"on\":" + std::string(value == "on" ? "true" : "false"));
    } else if (command == "release") {
      std::string which; input >> which;
      std::vector<Held> released;
      {
        std::lock_guard lock(mutex_);
        if (which == "presentation") released.swap(presentation_);
        else if (which == "recorder") released.swap(recorder_);
      }
      Diagnostic("released", ",\"references\":" + std::to_string(released.size()));
    } else if (command == "held") {
      std::lock_guard lock(mutex_);
      for (const auto& group : {&presentation_, &recorder_}) for (const auto& item : *group) {
        std::vector<float> data(item.packet->GetByteSize() / 4);
        item.packet->ReadSamples(data.data(), item.packet->GetByteSize(), 0);
        Diagnostic("held-pcm", ",\"sequence\":" + std::to_string(item.packet->GetSequence()) +
              ",\"expected\":" + std::to_string(item.hash) +
              ",\"actual\":" + std::to_string(Hash(data.data(), item.packet->GetByteSize())));
      }
      Diagnostic("held-complete", ",\"references\":" + std::to_string(presentation_.size() + recorder_.size()));
    } else if (command == "snapshot") {
      std::string path; input >> path;
      std::shared_ptr<const alloy::reference::Picture> frame;
      { std::lock_guard lock(mutex_); frame = latest_; }
      if (frame) {
        std::vector<uint8_t> pixels(frame->GetByteSize());
        auto count = frame->ReadPixels(pixels.data(), pixels.size(), 0);
        std::ofstream file(path, std::ios::binary); file.write(reinterpret_cast<char*>(pixels.data()), count);
        file.close();
        Diagnostic("snapshot", ",\"ok\":" + std::string(file.good() && count == pixels.size() ? "true" : "false") +
              ",\"bytes\":" + std::to_string(count) +
              ",\"width\":" + std::to_string(frame->GetWidth()) + ",\"height\":" + std::to_string(frame->GetHeight()));
      }
    } else if (command == "close") {
      CefRefPtr<AlloyGuestSession> session;
      { std::lock_guard lock(mutex_); session = session_; }
      if (session) session->Close();
      Diagnostic("close-queued");
    } else if (command == "quit") return false;
    else GradingReceipt("invalid-command");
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
    player_.OnSessionClosed();
    if (gpu_reader_) gpu_reader_->OnSessionClosed();
    return ok;
  }
 private:
  void OverlayCommand(CefRefPtr<CefDictionaryValue> data, CefRefPtr<AlloyGuestView> view,
                      CefRefPtr<AlloyGuestStream> stream, uint64_t document,
                      uint64_t generation, uint64_t capture) {
    const auto kind = data->GetString("kind").ToString();
    const int x = data->GetInt("x");
    const int y = data->GetInt("y");
    const auto surface = static_cast<uint64_t>(data->GetInt("surface"));
    uint64_t id = 0;
    bool queued = false;
    if (kind == "focus") {
      id = stream->SendFocus("app", document, generation, true, capture);
    } else if (kind == "pointer") {
      id = stream->SendPointer("app", document, generation, surface, x, y,
                              data->GetString("action"), data->GetInt("button"), 1, 0, capture);
    } else if (kind == "wheel") {
      id = stream->SendWheel("app", document, generation, surface, x, y, 0, data->GetInt("dy"), 0, capture);
    } else if (kind == "key") {
      CefKeyEvent event;
      event.type = KEYEVENT_CHAR;
      event.character = data->GetInt("character");
      event.unmodified_character = event.character;
      event.windows_key_code = event.character;
      id = stream->SendKey("app", document, generation, event, capture);
    } else if (kind == "ime-set") {
      auto text = data->GetString("text");
      const auto end = static_cast<int>(text.length());
      CefCompositionUnderline underline;
      underline.range = CefRange(0, end);
      underline.color = 0xff202020;
      underline.style = CEF_CUS_SOLID;
      id = stream->SetComposition("app", document, generation, text, {underline},
                                 CefRange(-1, -1), CefRange(end, end), capture);
    } else if (kind == "ime-commit") {
      id = stream->CommitText("app", document, generation, data->GetString("text"),
                             CefRange(-1, -1), 0, capture);
    } else if (kind == "menu-decision") {
      CefRefPtr<AlloyGuestMenuRequest> menu;
      {
        std::lock_guard lock(mutex_);
        menu = menu_;
      }
      if (menu) {
        queued = data->GetBool("cancel") ? menu->Cancel("app", capture) :
            menu->Select(data->GetInt("command"), 0, false, "app", capture);
      }
    } else if (kind == "ax") {
      uint64_t tree_generation = 0, node_generation = 0;
      if (auto ax = view->GetAccessibility();
          ax && ParseReceiptCapacity(data->GetString("tree_generation").ToString(), tree_generation) &&
          ParseReceiptCapacity(data->GetString("node_generation").ToString(), node_generation)) {
        id = ax->SendAction("app", document, generation, data->GetString("tree"), tree_generation,
                            data->GetInt("node"), node_generation, "default", "", 0, 0, capture);
      }
    } else if (kind == "gap") {
      std::lock_guard lock(mutex_);
      const int packets = data->GetInt("packets");
      queued = packets > 0 && overlay_gap_.Arm(packets);
    }
    Diagnostic("overlay-queued", ",\"kind\":" + Quote(kind) +
          ",\"ok\":" + (id || queued ? "true" : "false") +
          ",\"id\":" + std::to_string(id) + ",\"capture_us\":" + std::to_string(capture) +
          ",\"view\":" + std::to_string(view->GetId()) + ",\"document\":" + std::to_string(document) +
          ",\"generation\":" + std::to_string(generation));
  }

  void RetireInputLocked() {
    if (input_target_) input_target_->Retire();
    input_target_ = nullptr;
  }
  uint64_t NativeInput(const WindowInput& event) {
    if (!input_seat_) input_seat_ = AlloyCreateInputSeat();
    auto raw = alloy::reference::MakeRawInput(event);
    if (!input_seat_ || !raw) return 0;
    CefRefPtr<AlloyInputTarget> target;
    {
      std::lock_guard lock(mutex_);
      if (event.document == document_ && event.generation == geometry_) target = input_target_;
    }
    auto result = input_seat_->Feed(target, raw);
    return result ? result->GetInteractionId(0) : 0;
  }
  struct Held { CefRefPtr<AlloyGuestAudioPacket> packet; uint64_t hash; };
  struct HeldFrame { CefRefPtr<AlloyGuestFrame> frame; uint64_t hash; };
  std::mutex mutex_;
  std::condition_variable cv_;
  bool closed_ = false, failed_ = false, retain_ = false;
  bool stall_media_ = false;
  std::atomic<bool> player_started_{false};
  std::atomic<bool> interactive_{false};
  CefRefPtr<AlloyInputSeat> input_seat_;  // Wayland sequence.
  CefRefPtr<AlloyInputTarget> input_target_;  // Under mutex_.
  int64_t clock_offset_ = 0;
  alloy::reference::InteractiveClickReceipts click_receipts_;
  bool clock_valid_ = false;
  bool wayland_window_ = false;
  bool native_timing_ = false;
  bool display_only_ = false;
  bool overlay_ = false;
  alloy::reference::OverlayAudioGap overlay_gap_;  // Under mutex_.
    bool gpu_mode_ = false, retain_gpu_ = false;
    uint64_t adapter_ = 0;
  std::string requested_adapter_;
  std::unique_ptr<alloy::reference::GpuReader> gpu_reader_;
  std::vector<HeldFrame> gpu_presentation_, gpu_recorder_;
  alloy::reference::Player player_;
  uint64_t document_ = 0, geometry_ = 0;
  std::optional<alloy::reference::WindowGeometry> configured_geometry_;
  CefRefPtr<AlloyGuestSession> session_;
  CefRefPtr<AlloyGuestView> view_;
  CefRefPtr<AlloyGuestStream> stream_;
  CefRefPtr<AlloyGuestMedia> media_;
  CefRefPtr<AlloyGuestMenuRequest> menu_;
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
  bool display_only = false;
  bool overlay = false;
  std::string node, display;
  uint64_t receipt_capacity = 0;
  for (int i = 1; i < argc; ++i) {
    const std::string argument = argv[i];
    if (argument == "--developmental-unavailable") developmental = true;
    else if (argument == "--wayland-window") window = true;
    else if (argument == "--display-only") display_only = true;
    else if (argument == "--acceptance-overlay") overlay = true;
    else if (argument == "--native-frame-timing") native_timing = true;
    else if (argument == "--gpu-adapter" && i + 1 < argc) node = argv[++i];
    else if (argument == "--gpu-display" && i + 1 < argc) display = argv[++i];
    else if (argument == "--grading-receipts" && i + 1 < argc && !receipt_capacity) {
      if (!ParseReceiptCapacity(argv[++i], receipt_capacity)) return 2;
    }
    else return 2;
  }
  if ((node.empty() && !display.empty()) || (display_only && !window)) return 2;
  if (overlay && (window || !node.empty() || receipt_capacity)) return 2;
  ReferenceReceipts receipts;
  if (receipt_capacity) {
    if (!receipts.Open("grading-receipts.bin", receipt_capacity)) {
      std::perror("cannot preallocate grading receipts");
      return 1;
    }
    grading_receipts = &receipts;
  }
  ReferenceEventLog log(stdout, 4096, LogDropReceipt);
  event_log = &log;
  CefRefPtr<Consumer> consumer = new Consumer;
  bool ok = consumer->Start(developmental, node, display, window, native_timing, display_only, overlay);
  if (ok) {
    std::string line;
    while (std::getline(std::cin, line) && consumer->Command(line)) {}
    ok = consumer->Finish();
  } else if (!grading_receipts) {
    return 1;
  } else {
    GradingReceipt("unavailable", ",\"reason\":\"protected session did not start\"");
  }
  consumer = nullptr;
  if (grading_receipts) {
    GradingReceipt("finished", ok ? ",\"ok\":true" : ",\"ok\":false");
    // Exhaustion is already visible in the mapping, even with a blocked
    // diagnostic sink. Do not let joining that sink mask the failed run.
    if (!receipts.Seal()) std::_Exit(1);
    log.Close();  // A diagnostic sink error is not a grading error.
    return ok ? 0 : 1;
  }
  return log.Close(ok ? EventLine("finished") : std::string{}) && ok ? 0 : 1;
}
