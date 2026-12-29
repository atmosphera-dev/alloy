// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Synthetic acceptance consumer. Input goes through the translated public SDK.
#include "base/process/alloy_guest_runtime.h"
#include "brave/alloy/guest/protocol/wire.h"
#include "include/alloy/alloy_guest_session.h"
#include "include/alloy/alloy_input.h"
#include "include/cef_api_hash.h"
#include "include/cef_parser.h"
#include "sandbox/linux/system_headers/linux_syscalls.h"

#include <linux/input-event-codes.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
std::mutex output_mutex;
std::string Quote(const std::string& text) {
  std::ostringstream output;
  output << '"';
  for (unsigned char c : text) {
    if (c == '\\' || c == '"') output << '\\' << static_cast<char>(c);
    else if (c < 32) output << "\\u" << std::hex << std::setw(4) << std::setfill('0') << static_cast<int>(c);
    else output << static_cast<char>(c);
  }
  output << '"';
  return output.str();
}
void Event(const std::string& event, const std::string& fields = {}) {
  std::lock_guard guard(output_mutex);
  std::cout << "GUEST_STREAM_EVENT {\"event\":" << Quote(event)
            << ",\"thread\":" << std::hash<std::thread::id>{}(std::this_thread::get_id())
            << fields << "}" << std::endl;
}
uint64_t WireNumber(std::string_view bytes) {
  uint64_t value = 0;
  for (unsigned char byte : bytes) value = (value << 8) | byte;
  return value;
}
template <size_t N>
bool ReadWireFields(std::string_view payload, std::array<std::string_view, N>& fields) {
  for (auto& field : fields) {
    if (payload.size() < 4) return false;
    const auto size = WireNumber(payload.substr(0, 4));
    payload.remove_prefix(4);
    if (payload.size() < size) return false;
    field = payload.substr(0, size);
    payload.remove_prefix(size);
  }
  return payload.empty();
}
bool IsSeatButtonPacket(std::string_view packet, uint64_t view, uint64_t id) {
  // Only a complete target-input envelope on the stopped browser's control
  // lane counts. The extension call ID is distinct from the interaction ID.
  constexpr uint64_t kExtensionCall = 19;
  if (packet.size() < ALLOY_GUEST_ENVELOPE_SIZE || !packet.starts_with("AGS1") ||
      WireNumber(packet.substr(4, 2)) != ALLOY_GUEST_PROTOCOL_VERSION ||
      WireNumber(packet.substr(6, 2)) != kExtensionCall ||
      WireNumber(packet.substr(40, 8)) != view) return false;
  const auto payload = packet.substr(ALLOY_GUEST_ENVELOPE_SIZE);
  if (WireNumber(packet.substr(8, 4)) != payload.size()) return false;
  std::array<std::string_view, 4> extension;
  std::array<std::string_view, 10> input;
  if (!ReadWireFields(payload, extension) || extension[0] != "1" ||
      extension[2] != "target-input" || !ReadWireFields(extension[3], input) ||
      input[0] != std::to_string(id) || input[6] != "seat-fixture" ||
      input[7] != "pointer") return false;
  auto value = CefParseJSON(std::string(input[9]), JSON_PARSER_RFC);
  auto details = value ? value->GetDictionary() : nullptr;
  return details && details->GetString("action") == "down";
}
bool PeekSeatButton(int socket, uint64_t view, uint64_t id) {
  std::array<char, ALLOY_GUEST_CONTROL_CHUNK_SIZE> packet;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  do {
    const auto count = recv(socket, packet.data(), packet.size(), MSG_PEEK | MSG_DONTWAIT);
    if (count > 0) {
      if (IsSeatButtonPacket({packet.data(), static_cast<size_t>(count)}, view, id)) return true;
    } else if (count < 0 && (errno == EAGAIN || errno == EINTR)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } else {
      return false;
    }
  } while (std::chrono::steady_clock::now() < deadline);
  return false;
}
bool BufferedSeatButton(int pid, uint64_t inode, uint64_t view, uint64_t id) {
  // The harness owns and stops our descendant before requesting this peek.
  // Pin its socket by inode and restore the shared peek offset before resume.
  const int process = syscall(__NR_pidfd_open, pid, 0);
  if (process < 0) return false;
  const int socket = syscall(__NR_pidfd_getfd, process, ALLOY_GUEST_CONTROL_FD, 0);
  close(process);
  if (socket < 0) return false;
  struct stat info;
  int original_offset;
  socklen_t size = sizeof(original_offset);
  const int start = 0;
  bool observed = false;
  if (fstat(socket, &info) == 0 && S_ISSOCK(info.st_mode) && info.st_ino == inode &&
      getsockopt(socket, SOL_SOCKET, SO_PEEK_OFF, &original_offset, &size) == 0 &&
      setsockopt(socket, SOL_SOCKET, SO_PEEK_OFF, &start, sizeof(start)) == 0) {
    observed = PeekSeatButton(socket, view, id);
    if (setsockopt(socket, SOL_SOCKET, SO_PEEK_OFF, &original_offset, size) != 0)
      observed = false;
  }
  close(socket);
  return observed;
}
uint64_t Checksum(const std::vector<uint8_t>& pixels) {
  uint64_t hash = 1469598103934665603ULL;
  for (auto byte : pixels) hash = (hash ^ byte) * 1099511628211ULL;
  return hash;
}
uint64_t Checksum(CefRefPtr<AlloyGuestFrame> frame) {
  std::vector<uint8_t> pixels(frame->GetByteSize());
  if (frame->ReadPixels(pixels.data(), pixels.size(), 0) != pixels.size()) return 0;
  return Checksum(pixels);
}
struct Held {
  CefRefPtr<AlloyGuestFrame> frame;
  uint64_t checksum;
};
class Observer final : public AlloyGuestStreamHandler {
 public:
  using Window = std::function<void(uint64_t, CefRefPtr<AlloyGuestPopup>, const CefString&,
                                    const CefString&, int, bool, const CefRect&)>;
  Observer(uint64_t view, std::function<void(CefRefPtr<AlloyGuestFrame>)> frame, Window window)
      : view_(view), frame_(std::move(frame)), window_(std::move(window)) {}
  void OnConfigured(uint64_t generation, int width, int height, double scale) override {
    Event("configured", Field() + ",\"generation\":" + std::to_string(generation) +
          ",\"width\":" + std::to_string(width) + ",\"height\":" + std::to_string(height) +
          ",\"scale\":" + std::to_string(scale));
  }
  void OnFrame(CefRefPtr<AlloyGuestFrame> frame) override { frame_(frame); }
  void OnInteraction(CefRefPtr<AlloyGuestInteraction> value) override {
    auto data = CefValue::Create(); data->SetDictionary(value->GetDetails());
    Event("interaction", Field() + ",\"id\":" + std::to_string(value->GetId()) +
          ",\"document\":" + std::to_string(value->GetDocumentId()) +
          ",\"generation\":" + std::to_string(value->GetGeneration()) +
          ",\"surface\":" + std::to_string(value->GetSurface()) +
          ",\"source\":" + Quote(value->GetSource().ToString()) +
          ",\"kind\":" + Quote(value->GetKind().ToString()) +
          ",\"capture_us\":" + std::to_string(value->GetAppCaptureTimeUs()) +
          ",\"dispatch_us\":" + std::to_string(value->GetDispatchTimeUs()) +
          ",\"outcome\":" + Quote(value->GetOutcome().ToString()) +
          ",\"details\":" + CefWriteJSON(data, JSON_WRITER_DEFAULT).ToString());
  }
  void OnPopup(bool visible, const CefRect& bounds, uint64_t generation) override {
    Event("popup", Field() + ",\"visible\":" + (visible ? "true" : "false") +
          ",\"x\":" + std::to_string(bounds.x) + ",\"y\":" + std::to_string(bounds.y) +
          ",\"width\":" + std::to_string(bounds.width) + ",\"height\":" + std::to_string(bounds.height) +
          ",\"generation\":" + std::to_string(generation));
  }
  void OnWindowOpen(CefRefPtr<AlloyGuestPopup> popup, const CefString& url,
      const CefString& name, int disposition, bool gesture, const CefRect& bounds) override {
    window_(view_, popup, url, name, disposition, gesture, bounds);
  }
  void OnWindowRetired(uint64_t id, const CefString& reason) override {
    Event("window-retired", Field() + ",\"id\":" + std::to_string(id) + ",\"reason\":" + Quote(reason.ToString()));
  }
  void OnCursor(int type, CefRefPtr<CefBinaryValue> pixels, int width, int height,
      int hx, int hy, double scale, uint64_t generation) override {
    std::vector<uint8_t> bytes(pixels ? pixels->GetSize() : 0);
    if (pixels) pixels->GetData(bytes.data(), bytes.size(), 0);
    uint64_t checksum = 1469598103934665603ULL;
    for (auto byte : bytes) checksum = (checksum ^ byte) * 1099511628211ULL;
    Event("cursor", Field() + ",\"type\":" + std::to_string(type) +
          ",\"width\":" + std::to_string(width) + ",\"height\":" + std::to_string(height) +
          ",\"hotspot_x\":" + std::to_string(hx) + ",\"hotspot_y\":" + std::to_string(hy) +
          ",\"scale\":" + std::to_string(scale) + ",\"generation\":" + std::to_string(generation) +
          ",\"bytes\":" + std::to_string(bytes.size()) + ",\"checksum\":" + std::to_string(checksum) +
          ",\"b\":" + std::to_string(bytes.empty() ? 0 : bytes[0]) +
          ",\"g\":" + std::to_string(bytes.empty() ? 0 : bytes[1]) +
          ",\"r\":" + std::to_string(bytes.empty() ? 0 : bytes[2]) +
          ",\"a\":" + std::to_string(bytes.empty() ? 0 : bytes[3]));
  }
  void OnImeBounds(const CefRange& selection, const std::vector<CefRect>& bounds, uint64_t generation) override {
    std::string rectangles = "[";
    for (const auto& rect : bounds) {
      if (rectangles.size() > 1) rectangles += ",";
      rectangles += "[" + std::to_string(rect.x) + "," + std::to_string(rect.y) + "," +
                      std::to_string(rect.width) + "," + std::to_string(rect.height) + "]";
    }
    Event("ime-bounds", Field() + ",\"generation\":" + std::to_string(generation) +
          ",\"from\":" + std::to_string(selection.from) + ",\"to\":" + std::to_string(selection.to) +
          ",\"bounds\":" + rectangles + "]");
  }
  void OnUnavailable() override { Event("unavailable", Field()); }
  void OnClosed() override { Event("stream-closed", Field()); }
  void OnPresentationTiming(uint64_t epoch, bool phased, uint64_t begin,
                            uint64_t interval, uint64_t budget) override {
    Event("native-frame-clock", Field() + ",\"epoch\":" + std::to_string(epoch) +
          ",\"phased\":" + (phased ? "true" : "false") +
          ",\"begin\":" + std::to_string(begin) + ",\"interval\":" + std::to_string(interval) +
          ",\"budget\":" + std::to_string(budget));
  }
 private:
  std::string Field() const { return ",\"view\":" + std::to_string(view_); }
  const uint64_t view_;
  const std::function<void(CefRefPtr<AlloyGuestFrame>)> frame_;
  const Window window_;
  IMPLEMENT_REFCOUNTING(Observer);
};
class Consumer final : public AlloyGuestSessionHandler,
                       public AlloyGuestViewHandler {
 public:
  bool Start(const std::string& gpu_node) {
    auto settings = gpu_node.empty()
        ? AlloyCreateGuestSettings("memory", "keep", "unavailable", true, "")
        : AlloyCreateGuestGpuSettings("memory", "keep", "unavailable", true, "", gpu_node, "", true);
    recovery_probe_ = !gpu_node.empty();
    auto session = AlloyStartGuestSession(settings, this);
    if (!session) return false;
    std::lock_guard guard(mutex_);
    if (!session_) session_ = std::move(session);
    return true;
  }
  void OnPrepared(CefRefPtr<AlloyGuestSession> session,
                    CefRefPtr<AlloyGuestProtection>,
                    CefRefPtr<AlloyGuestCapabilities> capabilities) override {
    { std::lock_guard guard(mutex_); session_ = session; }
    Event("prepared", ",\"stream\":" + std::string(capabilities->IsAvailable("stream") ? "true" : "false") +
          ",\"gpu_pictures\":" + (capabilities->IsAvailable("gpu_pictures") ? "true" : "false"));
    session->Accept();
  }
  void OnStateChanged(CefRefPtr<AlloyGuestSession> session, const CefString& state) override {
    Event("state", ",\"state\":" + Quote(state.ToString()));
    if (state == "ACTIVE") session->CreateView(128, 96, this);
  }
  void OnClosed(CefRefPtr<AlloyGuestSession>, const CefString& reason) override {
    Event("closed", ",\"reason\":" + Quote(reason.ToString()));
    std::lock_guard guard(mutex_);
    closed_ = true; session_ = nullptr; closed_cv_.notify_all();
  }
  void OnReady(CefRefPtr<AlloyGuestView> view) override {
    auto stream = view->GetStream();
    Geometry geometry{128, 96, 1};
    {
      std::lock_guard guard(mutex_);
      if (!view_) { view_ = view; stream_ = stream; }
      views_[view->GetId()] = view; streams_[view->GetId()] = stream;
      if (auto found = geometry_.find(view->GetId()); found != geometry_.end()) geometry = found->second;
    }
    Event("view-ready", ",\"view\":" + std::to_string(view->GetId()));
    WaitForReadyRelease(view->GetId());
    auto self = CefRefPtr<Consumer>(this);
    CefRefPtr<Observer> observer = new Observer(view->GetId(), [self, id = view->GetId()](CefRefPtr<AlloyGuestFrame> frame) {
      if (self->recovery_probe_) self->RecoveryFrame(id, frame);
      else self->Frame(frame);
    }, [self](uint64_t parent, CefRefPtr<AlloyGuestPopup> popup, const CefString& url,
               const CefString& name, int disposition, bool gesture, const CefRect& bounds) {
      { std::lock_guard guard(self->mutex_); self->windows_[popup->GetId()] = popup; }
      Event("window-open", ",\"view\":" + std::to_string(parent) + ",\"id\":" + std::to_string(popup->GetId()) +
            ",\"url\":" + Quote(url.ToString()) + ",\"name\":" + Quote(name.ToString()) +
            ",\"disposition\":" + std::to_string(disposition) + ",\"gesture\":" + (gesture ? "true" : "false") +
            ",\"width\":" + std::to_string(bounds.width) + ",\"height\":" + std::to_string(bounds.height));
    });
    bool queued = stream && stream->Start(observer, 3, 8 * 1024 * 1024);
    Event("start-queued", ",\"ok\":" + std::string(queued ? "true" : "false"));
    if (queued) stream->Configure(geometry.width, geometry.height, geometry.scale, 30);
  }
  void OnTitleChanged(CefRefPtr<AlloyGuestView> view, uint64_t document, const CefString& title) override {
    Event("title", ",\"view\":" + std::to_string(view->GetId()) + ",\"document\":" + std::to_string(document) + ",\"title\":" + Quote(title.ToString()));
    if (title.ToString().starts_with("INPUT:{\"clicks\":1,")) {
      std::function<void()> work;
      { std::lock_guard guard(mutex_); work = std::exchange(retire_on_title_, {}); }
      if (work) work();
    }
  }
  void OnNavigationComplete(CefRefPtr<AlloyGuestView> view, uint64_t request,
                            uint64_t document, int status) override {
    Event("load", ",\"view\":" + std::to_string(view->GetId()) +
          ",\"request\":" + std::to_string(request) +
          ",\"document\":" + std::to_string(document) + ",\"status\":" + std::to_string(status));
  }
  void OnNavigationStateChanged(CefRefPtr<AlloyGuestView>, const CefString&,
                                bool, bool, bool) override {}
  void QueueNavigation(CefRefPtr<AlloyGuestView> view, const std::string& url) {
    const auto request = view ? view->Navigate(url) : 0;
    Event("navigate-queued", ",\"ok\":" + std::string(request ? "true" : "false") +
          ",\"request\":" + std::to_string(request));
  }
  void OnClosed(CefRefPtr<AlloyGuestView> view, const CefString& reason) override {
    Event("view-closed", ",\"view\":" + std::to_string(view->GetId()) + ",\"reason\":" + Quote(reason.ToString()));
  }
  void Frame(CefRefPtr<AlloyGuestFrame> frame) {
    auto snapshot = std::make_shared<Snapshot>();
    snapshot->generation = frame->GetGeneration(); snapshot->sequence = frame->GetSequence();
    snapshot->capture_us = frame->GetCaptureTimeUs(); snapshot->stride = frame->GetStride();
    snapshot->width = frame->GetWidth(); snapshot->height = frame->GetHeight();
    snapshot->pixels.resize(frame->GetByteSize());
    if (frame->ReadPixels(snapshot->pixels.data(), snapshot->pixels.size(), 0) != snapshot->pixels.size()) {
      Event("unavailable"); return;
    }
    const auto checksum = Checksum(snapshot->pixels);
    uint8_t first[4] = {}, middle[4] = {}, last[4] = {}, left[4] = {}, right[4] = {};
    frame->ReadPixels(first, 4, 0);
    frame->ReadPixels(middle, 4, frame->GetStride() * (frame->GetHeight() / 2) + 4 * (frame->GetWidth() / 2));
    frame->ReadPixels(last, 4, frame->GetByteSize() - 4);
    frame->ReadPixels(left, 4, frame->GetStride() * (frame->GetHeight() / 2) + 4 * (frame->GetWidth() / 4));
    frame->ReadPixels(right, 4, frame->GetStride() * (frame->GetHeight() / 2) + 4 * (frame->GetWidth() * 3 / 4));
    bool pattern = first[3] == 255 && first[2] == (first[0] * 3) % 256 &&
                   first[1] == (first[0] * 5) % 256;
    for (int i = 0; i < 4; ++i) pattern = pattern && first[i] == middle[i] && first[i] == last[i];
    bool split = left[3] == 255 && right[3] == 255 &&
        left[2] == left[0] * 3 % 256 && left[1] == left[0] * 5 % 256 &&
        right[2] == right[0] * 3 % 256 && right[1] == right[0] * 5 % 256;
    for (int i = 0; i < 4; ++i) split = split && first[i] == left[i] && last[i] == right[i];
    {
      std::lock_guard guard(mutex_);
      // Readiness publishes copied consumer pixels, not an extra pool lease
      // that could prevent a replacement from using the full frame budget.
      if (!frame->GetSurface()) latest_[frame->GetViewId()] = std::move(snapshot);
    }
    Event("frame", ",\"view\":" + std::to_string(frame->GetViewId()) +
          ",\"document\":" + std::to_string(frame->GetDocumentId()) +
          ",\"generation\":" + std::to_string(frame->GetGeneration()) +
          ",\"surface\":" + std::to_string(frame->GetSurface()) +
          ",\"sequence\":" + std::to_string(frame->GetSequence()) +
          ",\"dropped\":" + std::to_string(frame->GetDroppedCount()) +
          ",\"capture_us\":" + std::to_string(frame->GetCaptureTimeUs()) +
          ",\"width\":" + std::to_string(frame->GetWidth()) +
          ",\"height\":" + std::to_string(frame->GetHeight()) +
          ",\"stride\":" + std::to_string(frame->GetStride()) +
          ",\"bytes\":" + std::to_string(frame->GetByteSize()) +
          ",\"checksum\":" + std::to_string(checksum) +
          ",\"source_frame\":" + std::to_string(first[0]) +
          ",\"left_frame\":" + std::to_string(left[0]) +
          ",\"right_frame\":" + std::to_string(right[0]) +
          ",\"color\":[" + std::to_string(middle[2]) + "," + std::to_string(middle[1]) + "," +
          std::to_string(middle[0]) + "]"
          ",\"split_pattern\":" + std::string(split ? "true" : "false") +
          ",\"pattern\":" + std::string(pattern ? "true" : "false"));
    std::unique_lock lock(mutex_);
    if ((input_frame_requested_ || keep_input_frame_) && frame->GetDocumentId() && !frame->GetSurface()) {
      input_frame_ = frame;
      if (std::exchange(input_frame_requested_, false)) ReportSeatFrame();
    }
    if (retain_ && frame->GetDocumentId() && (pattern || split)) {
      presentation_.push_back({frame, checksum});
      recorder_.push_back({frame, checksum});
    }
    stall_cv_.wait(lock, [this] { return !stall_; });
  }
  bool Command(const std::string& line) {
    std::istringstream input(line);
    std::string operation;
    input >> operation;
    CefRefPtr<AlloyGuestView> view;
    CefRefPtr<AlloyGuestStream> stream;
    CefRefPtr<AlloyGuestSession> session;
    { std::lock_guard guard(mutex_); view = view_; stream = stream_; session = session_; }
    if (operation == "seat-hold-frame") {
      std::lock_guard guard(mutex_);
      if (input_frame_) ReportSeatFrame();
      else input_frame_requested_ = true;
    } else if (operation == "seat-track-frames") {
      std::lock_guard guard(mutex_);
      keep_input_frame_ = true;
      Event("seat-tracking");
    } else if (operation == "seat") {
      std::string what; input >> what;
      uint64_t id = 0;
      if (what == "create") {
        CefRefPtr<AlloyGuestFrame> frame;
        { std::lock_guard guard(mutex_); frame = input_frame_; }
        target_ = AlloyCreateGuestInputTarget(stream, frame);
        if (!seat_) seat_ = AlloyCreateInputSeat();
      } else if (what == "retire") {
        if (target_) target_->Retire();
      } else if (what == "press") {
        double x = 0, y = 0; input >> x >> y;
        id = PressSeat(seat_, target_, x, y);
      } else if (what == "buffered") {
        int pid = 0;
        uint64_t inode = 0, button = 0;
        if ((input >> pid >> inode >> button) && pid > 0 && inode && button && view &&
            BufferedSeatButton(pid, inode, view->GetId(), button)) id = button;
        Event("seat-button-buffered", ",\"id\":" + std::to_string(id));
        return true;
      } else if (what == "retire-on-title" && seat_ && target_) {
        double x = 0, y = 0; input >> x >> y;
        std::lock_guard guard(mutex_);
        retire_on_title_ = [seat = seat_, target = target_, x, y] {
          // OnTitleChanged runs on the session I/O thread. Neither command
          // can be drained until this callback returns, so this is not a race.
          const auto queued = PressSeat(seat, target, x, y);
          target->Retire();
          Event("seat-queued-and-retired", ",\"id\":" + std::to_string(queued));
        };
      }
      Event("seat-command", ",\"id\":" + std::to_string(id) +
            ",\"target\":" + (target_ ? "true" : "false"));
    } else if (operation == "feedback") {
      uint64_t doc = 0, gen = 0, epoch = 0, reference = 0, ready = 0, selected = 0;
      uint64_t submitted = 0, latch = 0, presented = 0, uncertainty = 0;
      uint32_t refresh = 0;
      const bool queued = (input >> doc >> gen >> epoch >> reference >> ready >> selected >>
          submitted >> latch >> presented >> refresh >> uncertainty) && stream &&
          stream->ReportPresentationFeedback(doc, gen, epoch, reference, ready, selected,
                                             submitted, latch, presented, refresh, uncertainty);
      Event("feedback-queued", std::string(",\"ok\":") + (queued ? "true" : "false"));
    } else if (operation == "input") {
      uint64_t target = 0, document = 0, generation = 0, capture = 0;
      std::string source, kind;
      input >> target >> source >> document >> generation >> capture >> kind;
      {
        std::lock_guard guard(mutex_);
        if (!target && view_) target = view_->GetId();
        auto found = streams_.find(target); stream = found == streams_.end() ? nullptr : found->second;
      }
      uint64_t id = 0;
      if (stream && kind == "pointer") {
        std::string action; int x = 0, y = 0, button = 0, clicks = 0; uint64_t surface = 0; uint32_t modifiers = 0;
        input >> action >> x >> y >> surface >> button >> clicks >> modifiers;
        id = stream->SendPointer(source, document, generation, surface, x, y, action, button, clicks, modifiers, capture);
      } else if (stream && kind == "wheel") {
        int x = 0, y = 0, dx = 0, dy = 0; uint64_t surface = 0; uint32_t modifiers = 0;
        input >> x >> y >> surface >> dx >> dy >> modifiers;
        id = stream->SendWheel(source, document, generation, surface, x, y, dx, dy, modifiers, capture);
      } else if (stream && kind == "key") {
        CefKeyEvent event; int type = 0, character = 0, unmodified = 0, system = 0, editable = 0;
        input >> type >> event.windows_key_code >> event.native_key_code >> character >> unmodified >> event.modifiers >> system >> editable;
        event.type = static_cast<cef_key_event_type_t>(type); event.character = character;
        event.unmodified_character = unmodified; event.is_system_key = system; event.focus_on_editable_field = editable;
        id = stream->SendKey(source, document, generation, event, capture);
      } else if (stream && kind == "touch") {
        CefTouchEvent event; int type = 0, pointer = 0; uint64_t surface = 0;
        input >> event.id >> type >> event.x >> event.y >> surface >> event.pressure >> event.radius_x >> event.radius_y >> event.rotation_angle >> event.modifiers >> pointer;
        event.type = static_cast<cef_touch_event_type_t>(type); event.pointer_type = static_cast<cef_pointer_type_t>(pointer);
        id = stream->SendTouch(source, document, generation, surface, event, capture);
      } else if (stream && kind == "focus") {
        int focus = 0; input >> focus; id = stream->SendFocus(source, document, generation, focus != 0, capture);
      } else if (stream && kind == "capture-lost") {
        id = stream->SendCaptureLost(source, document, generation, capture);
      } else if (stream && kind == "ime-set") {
        std::string text; int from = 0, to = 0, replacement_from = -1, replacement_to = -1;
        input >> std::quoted(text) >> from >> to >> replacement_from >> replacement_to;
        CefString value(text); CefCompositionUnderline underline;
        underline.range = CefRange(0, value.length()); underline.color = 0xff202020;
        underline.background_color = 0; underline.thick = false; underline.style = CEF_CUS_SOLID;
        id = stream->SetComposition(source, document, generation, value, {underline},
            CefRange(replacement_from, replacement_to), CefRange(from, to), capture);
      } else if (stream && kind == "ime-commit") {
        std::string text; int relative = 0, from = -1, to = -1;
        input >> std::quoted(text) >> relative >> from >> to;
        id = stream->CommitText(source, document, generation, text, CefRange(from, to), relative, capture);
      } else if (stream && kind == "ime-empty") {
        // Exercise the SDK's default-constructed empty CefString, not a parsed
        // non-null backing allocation that happens to have length zero.
        CefString empty;
        id = stream->CommitText(source, document, generation, empty, CefRange(-1, -1), 0, capture);
      } else if (stream && kind == "ime-finish") {
        int keep = 0; input >> keep; id = stream->FinishComposition(source, document, generation, keep != 0, capture);
      } else if (stream && kind == "ime-cancel") {
        id = stream->CancelComposition(source, document, generation, capture);
      }
      Event("queued-input", ",\"view\":" + std::to_string(target) + ",\"id\":" + std::to_string(id) +
            ",\"source\":" + Quote(source) + ",\"kind\":" + Quote(kind) +
            ",\"document\":" + std::to_string(document) + ",\"generation\":" + std::to_string(generation) +
            ",\"capture_us\":" + std::to_string(capture));
    } else if (operation == "window") {
      uint64_t id = 0; std::string decision; int width = 0, height = 0; double scale = 1;
      input >> id >> decision;
      CefRefPtr<AlloyGuestPopup> popup;
      { std::lock_guard guard(mutex_); if (auto found = windows_.find(id); found != windows_.end()) popup = found->second; }
      if (decision == "attach") {
        input >> width >> height >> scale;
        { std::lock_guard guard(mutex_); geometry_[id] = {width, height, scale}; }
        bool queued = popup && popup->Attach(width, height, scale, this);
        Event("window-attach-queued", ",\"id\":" + std::to_string(id) + ",\"ok\":" + (queued ? "true" : "false"));
      } else if (decision == "deny") {
        if (popup) popup->Deny();
        Event("window-deny-called", ",\"id\":" + std::to_string(id));
      }
    } else if (operation == "pixel") {
      uint64_t target = 0; int x = 0, y = 0; input >> target >> x >> y;
      std::shared_ptr<const Snapshot> frame;
      {
        std::lock_guard guard(mutex_);
        if (!target && view_) target = view_->GetId();
        if (auto found = latest_.find(target); found != latest_.end()) frame = found->second;
      }
      uint8_t bytes[4] = {};
      bool read = frame && x >= 0 && y >= 0 && x < frame->width && y < frame->height;
      if (read) memcpy(bytes, frame->pixels.data() + frame->stride * y + 4 * x, 4);
      Event("pixel", ",\"view\":" + std::to_string(target) + ",\"ok\":" + (read ? "true" : "false") +
            ",\"generation\":" + std::to_string(frame ? frame->generation : 0) +
            ",\"sequence\":" + std::to_string(frame ? frame->sequence : 0) +
            ",\"capture_us\":" + std::to_string(frame ? frame->capture_us : 0) +
            ",\"b\":" + std::to_string(bytes[0]) + ",\"g\":" + std::to_string(bytes[1]) +
            ",\"r\":" + std::to_string(bytes[2]) + ",\"a\":" + std::to_string(bytes[3]));
    } else if (operation == "ready-barrier") {
      uint64_t target = 0; input >> target;
      SetReadyBarrier(target);
    } else if (operation == "cpu-barrier") {
      uint64_t target = 0; input >> target;
      SetCpuBarrier(target);
    } else if (operation == "create-view") {
      CreateView(session);
    } else if (operation == "close-view") {
      uint64_t target = 0; input >> target;
      { std::lock_guard guard(mutex_); if (auto found = views_.find(target); found != views_.end()) view = found->second; else view = nullptr; }
      if (view) view->Close();
    } else if (operation == "navigate-view") {
      uint64_t target = 0; std::string url; input >> target >> url;
      { std::lock_guard guard(mutex_); if (auto found = views_.find(target); found != views_.end()) view = found->second; else view = nullptr; }
      QueueNavigation(view, url);
    } else if (operation == "navigate") {
      std::string url; input >> url;
      QueueNavigation(view, url);
    } else if (operation == "configure") {
      int width = 0, height = 0; double scale = 0; input >> width >> height >> scale;
      Event("configure-queued", ",\"ok\":" + std::string(stream && stream->Configure(width, height, scale, 30) ? "true" : "false"));
    } else if (operation == "retain") {
      std::string value; input >> value;
      { std::lock_guard guard(mutex_); retain_ = value == "on"; }
      Event("retaining", ",\"on\":" + std::string(value == "on" ? "true" : "false"));
    } else if (operation == "release") {
      std::string consumer; input >> consumer;
      std::vector<Held> released;
      {
        std::lock_guard guard(mutex_);
        if (consumer == "presentation" || consumer == "all") released.swap(presentation_);
        if (consumer == "recorder" || consumer == "all") {
          released.insert(released.end(), recorder_.begin(), recorder_.end()); recorder_.clear();
        }
      }
      released.clear();
      Event("released", ",\"consumer\":" + Quote(consumer));
    } else if (operation == "held") {
      std::vector<Held> held;
      { std::lock_guard guard(mutex_); held = presentation_; held.insert(held.end(), recorder_.begin(), recorder_.end()); }
      for (const auto& entry : held)
        Event("held-frame", ",\"generation\":" + std::to_string(entry.frame->GetGeneration()) +
              ",\"sequence\":" + std::to_string(entry.frame->GetSequence()) +
              ",\"expected\":" + std::to_string(entry.checksum) +
              ",\"actual\":" + std::to_string(Checksum(entry.frame)));
      Event("held-complete", ",\"references\":" + std::to_string(held.size()));
    } else if (operation == "stall") {
      std::string value; input >> value;
      { std::lock_guard guard(mutex_); stall_ = value == "on"; stall_cv_.notify_all(); }
      Event("stalling", ",\"on\":" + std::string(value == "on" ? "true" : "false"));
    } else if (operation == "close") {
      if (session) session->Close();
    } else if (operation == "terminate") {
      if (session) session->Terminate();
    } else if (operation == "quit") {
      if (session) session->Terminate();
      std::unique_lock lock(mutex_);
      stall_ = false; stall_cv_.notify_all();
      ready_barrier_ = cpu_barrier_ = 0; ready_cv_.notify_all();
      closed_cv_.wait(lock, [this] { return closed_; });
      lock.unlock();
      Command("release all");
      Event("finished");
      return false;
    } else {
      Event("invalid-command", ",\"command\":" + Quote(line));
    }
    return true;
  }
 private:
  void SetCpuBarrier(uint64_t view) {
    std::lock_guard lock(mutex_);
    cpu_barrier_ = view;
    ready_cv_.notify_all();
    Event("cpu-barrier", ",\"view\":" + std::to_string(view));
  }
  void RecoveryFrame(uint64_t view, CefRefPtr<AlloyGuestFrame> frame) {
    const bool gpu = frame->GetGpuBuffer() != nullptr;
    Event("recovery-frame", ",\"view\":" + std::to_string(view) +
          ",\"sequence\":" + std::to_string(frame->GetSequence()) +
          ",\"generation\":" + std::to_string(frame->GetGeneration()) +
          ",\"document\":" + std::to_string(frame->GetDocumentId()) +
          ",\"surface\":" + std::to_string(frame->GetSurface()) +
          ",\"reference\":" + std::to_string(frame->GetReferenceTimeUs()) +
          ",\"source\":" + std::to_string(frame->GetSourceTimeUs()) +
          ",\"gpu\":" + (gpu ? "true" : "false"));
    if (!gpu) {
      std::unique_lock lock(mutex_);
      ready_cv_.wait(lock, [this, view] { return cpu_barrier_ != view; });
    }
  }
  void CreateView(CefRefPtr<AlloyGuestSession> session) {
    const bool queued = session && session->CreateView(128, 96, this);
    Event("create-queued", queued ? ",\"ok\":true" : ",\"ok\":false");
  }
  void SetReadyBarrier(uint64_t view) {
    std::lock_guard lock(mutex_);
    ready_barrier_ = view;
    ready_cv_.notify_all();
    Event("ready-barrier", ",\"view\":" + std::to_string(view));
  }
  void WaitForReadyRelease(uint64_t view) {
    std::unique_lock lock(mutex_);
    if (ready_barrier_ != view) return;
    Event("ready-blocked", ",\"view\":" + std::to_string(view));
    ready_cv_.wait(lock, [this, view] { return ready_barrier_ != view; });
  }
  static uint64_t PressSeat(CefRefPtr<AlloyInputSeat> seat, CefRefPtr<AlloyInputTarget> target,
                            double x, double y) {
    if (!seat || !target) return 0;
    seat->Feed(target, AlloyInputMotion("seat-fixture", 1, 0, x, y));
    auto result = seat->Feed(target, AlloyInputButton("seat-fixture", 2, BTN_LEFT, true, x, y));
    return result && result->GetInteractionCount() ? result->GetInteractionId(0) : 0;
  }
  void ReportSeatFrame() {
    Event("seat-frame-held", ",\"generation\":" + std::to_string(input_frame_->GetGeneration()) +
          ",\"document\":" + std::to_string(input_frame_->GetDocumentId()));
  }
  struct Geometry { int width; int height; double scale; };
  struct Snapshot {
    uint64_t generation, sequence, capture_us;
    size_t stride;
    int width, height;
    std::vector<uint8_t> pixels;
  };
  std::mutex mutex_;
  std::condition_variable closed_cv_, stall_cv_;
  std::condition_variable ready_cv_;
  uint64_t ready_barrier_ = 0, cpu_barrier_ = 0;
  bool recovery_probe_ = false;
  bool closed_ = false, retain_ = false, stall_ = false;
  bool input_frame_requested_ = false;
  bool keep_input_frame_ = false;
  CefRefPtr<AlloyGuestFrame> input_frame_;
  CefRefPtr<AlloyInputSeat> seat_;
  CefRefPtr<AlloyInputTarget> target_;
  std::function<void()> retire_on_title_;
  CefRefPtr<AlloyGuestSession> session_;
  CefRefPtr<AlloyGuestView> view_;
  CefRefPtr<AlloyGuestStream> stream_;
  std::vector<Held> presentation_, recorder_;
  std::map<uint64_t, CefRefPtr<AlloyGuestView>> views_;
  std::map<uint64_t, CefRefPtr<AlloyGuestStream>> streams_;
  std::map<uint64_t, CefRefPtr<AlloyGuestPopup>> windows_;
  std::map<uint64_t, std::shared_ptr<const Snapshot>> latest_;
  std::map<uint64_t, Geometry> geometry_;
  IMPLEMENT_REFCOUNTING(Consumer);
};
}
int main(int argc, char** argv) {
  // Select/verify the SDK version without CefInitialize or CefExecuteProcess.
  const char* hash = cef_api_hash(CEF_API_VERSION, 0);
  if (!hash || strcmp(hash, CEF_API_HASH_PLATFORM)) return 1;
  CefRefPtr<Consumer> consumer = new Consumer;
  if (argc != 1 && (argc != 3 || std::string(argv[1]) != "--gpu-node")) return 1;
  if (!consumer->Start(argc == 3 ? argv[2] : "")) return 1;
  std::string line;
  while (std::getline(std::cin, line)) if (!consumer->Command(line)) return 0;
  consumer->Command("quit");
  return 0;
}
