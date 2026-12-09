// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/reference_clipboard.h"
#include "brave/alloy/guest/media/reference_clipboard_state.h"

#include <fcntl.h>
#include <sys/random.h>
#include <unistd.h>
#include <wayland-client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace alloy::reference {
namespace {

using Request = CefRefPtr<AlloyGuestClipboardRequest>;
using Formats = std::map<std::string, std::string>;
constexpr size_t kChunk = 65536;
constexpr int kConcealed = 4;  // AlloyGuestClipboardRequest::GetPrivacyFlags.
// Same bound as M5's Linux incremental clipboard read.
constexpr uint64_t kTransferUs = 10000000;
constexpr std::string_view kText = "text/plain";
constexpr std::string_view kUtf8Types[] = {"text/plain;charset=utf-8", "UTF8_STRING", kText};

std::string_view Format(std::string_view mime) {
  if (std::ranges::find(kUtf8Types, mime) != std::end(kUtf8Types)) return kText;
  if (mime == "text/html" || mime == "text/rtf" || mime == "image/svg+xml" ||
      mime == "image/png" || mime == "chromium/x-webkit-paste") return mime;
  // File capabilities and opaque app-specific formats have no desktop bridge.
  return {};
}

class DataReader final : public AlloyGuestDataHandler {
 public:
  using Completion = std::function<void(bool, uint64_t, CefRefPtr<CefBinaryValue>)>;
  explicit DataReader(Completion completion) : completion_(std::move(completion)) {}
  void OnRead(bool ok, uint64_t offset, CefRefPtr<CefBinaryValue> data) override {
    completion_(ok, offset, data);
  }
 private:
  Completion completion_;
  IMPLEMENT_REFCOUNTING(DataReader);
};

struct Copy : std::enable_shared_from_this<Copy> {
  Request request;
  Formats formats;
  std::function<void(std::shared_ptr<Copy>)> ready;
  uint32_t serial = 0;
  uint64_t focus_epoch = 0, order = 0;
  size_t index = 0;
  uint64_t offset = 0;

  // M5 data objects are request-scoped. Redeem each format in acknowledged
  // pieces and publish none of them if any of the reads fails or retires.
  void Read() {
    if (index == request->GetFormatCount()) {
      // Ask the original native request owner once more after staging the
      // bytes. An old data object or a locally queued completion is not
      // authority to start an external write.
      auto authority = request->GetData(0);
      auto check = new DataReader([self = shared_from_this()](bool ok, uint64_t,
                                                            CefRefPtr<CefBinaryValue>) {
        if (ok) self->ready(self);
        else self->request->Deny();
      });
      if (!authority || !authority->Read(0, 0, check)) request->Deny();
      return;
    }
    auto data = request->GetData(index);
    const auto name = request->GetFormatName(index).ToString();
    const std::string format(Format(name));
    if (!data || format.empty() || (!offset && formats.contains(format))) {
      request->Deny(); return;
    }
    auto& buffer = formats[format];
    const auto size = data->GetSize();
    if (size > buffer.max_size() || offset > size) { request->Deny(); return; }
    const auto count = std::min<uint64_t>(kChunk, size - offset);
    auto reader = new DataReader([self = shared_from_this(), format, size, count]
        (bool ok, uint64_t at, CefRefPtr<CefBinaryValue> bytes) {
      if (!ok || at != self->offset || (bytes ? bytes->GetSize() : 0) != count) {
        self->request->Deny(); return;
      }
      auto& buffer = self->formats[format];
      const auto previous = buffer.size();
      buffer.resize(previous + count);
      if (bytes && bytes->GetData(buffer.data() + previous, count, 0) != count) {
        self->request->Deny(); return;
      }
      self->offset += count;
      if (self->offset == size) { ++self->index; self->offset = 0; }
      self->Read();
    });
    if (!data->Read(offset, count, reader)) request->Deny();
  }
};

// Linux keeps the opposite end of a pipe's blocking mode independent.
bool Nonblocking(int fd) {
  const int flags = fcntl(fd, F_GETFL);
  return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

}  // namespace

// Integration callbacks and the Wayland loop exchange only self-contained work
// items. CEF references are released outside the mailbox lock.
class ClipboardRequests {
 public:
  enum class WriteResult { kPending, kCompleted, kRetired };
  using Commit = std::shared_ptr<const std::atomic<WriteResult>>;
  using Work = std::vector<std::pair<Request, std::shared_ptr<Copy>>>;
  explicit ClipboardRequests(CefRefPtr<AlloyGuestIntegration> integration)
      : integration_(std::move(integration)) {}
  void Post(Request request, std::shared_ptr<Copy> copy = {}) {
    std::lock_guard lock(mutex_);
    if (!open_) return;
    if (request->IsWrite()) {
      if (!copy) writes_.try_emplace(request->GetId(), std::make_shared<std::atomic<WriteResult>>(WriteResult::kPending));
      else if (!writes_.contains(request->GetId())) return;
    }
    work_.emplace_back(std::move(request), std::move(copy));
  }
  void End(uint64_t id, bool completed) {
    std::lock_guard lock(mutex_);
    auto terminal = writes_.extract(id);
    if (terminal) terminal.mapped()->store(completed ? WriteResult::kCompleted : WriteResult::kRetired);
  }
  Commit Track(const Request& request) {
    std::lock_guard lock(mutex_);
    auto current = writes_.find(request->GetId());
    return current == writes_.end() ? nullptr : current->second;
  }
  Work Take() {
    std::lock_guard lock(mutex_);
    return std::exchange(work_, {});
  }
  void Close() {
    Work discarded;
    CefRefPtr<AlloyGuestIntegration> integration;
    {
      std::lock_guard lock(mutex_);
      open_ = false;
      for (const auto& entry : writes_) entry.second->store(WriteResult::kRetired);
      writes_.clear();
      discarded.swap(work_);
      integration = std::move(integration_);
    }
  }
  void Changed() {
    CefRefPtr<AlloyGuestIntegration> integration;
    { std::lock_guard lock(mutex_); integration = integration_; }
    if (integration) integration->ClipboardChanged();
  }

 private:
  std::mutex mutex_;
  CefRefPtr<AlloyGuestIntegration> integration_;
  Work work_;
  std::map<uint64_t, std::shared_ptr<std::atomic<WriteResult>>> writes_;
  bool open_ = true;
};

namespace {
class Provider final : public AlloyGuestIntegrationHandler {
 public:
  explicit Provider(std::weak_ptr<ClipboardRequests> requests) : requests_(std::move(requests)) {}
  void OnClipboardRequest(Request request) override {
    if (request->IsPermissionQuery()) {
      // Keyboard editing does not grant a page the Async Clipboard API.
      request->CompletePermission(false);
    } else if (auto requests = requests_.lock()) {
      requests->Post(std::move(request));
    }
  }
  void OnDownloadProgress(const CefString&, const CefString&, int64_t, int64_t) override {}
  void OnFileSelection(CefRefPtr<AlloyGuestFileSelection>) override {}
  void OnMenuRequest(CefRefPtr<AlloyGuestMenuRequest>) override {}
  void OnDragRequest(CefRefPtr<AlloyGuestDragRequest>) override {}
  void OnFullscreenRequest(CefRefPtr<AlloyGuestFullscreenRequest>) override {}
  void OnFullscreenChanged(uint64_t, uint64_t, bool) override {}
  void OnDragOperationChanged(int, uint64_t) override {}
  void OnRequestEnded(uint64_t id, const CefString& reason) override {
    if (auto requests = requests_.lock()) requests->End(id, reason == "completed");
  }
  void OnUnavailable() override { OnClosed(); }
  void OnClosed() override { if (auto requests = requests_.lock()) requests->Close(); }
 private:
  const std::weak_ptr<ClipboardRequests> requests_;
  IMPLEMENT_REFCOUNTING(Provider);
};
}  // namespace

std::shared_ptr<ClipboardRequests> StartReferenceClipboard(
    CefRefPtr<AlloyGuestIntegration> integration) {
  if (!integration) return {};
  auto requests = std::make_shared<ClipboardRequests>(integration);
  return integration->Start(new Provider(requests)) ? requests : nullptr;
}

class WaylandClipboard::State {
 public:
  State(wl_display* display, std::shared_ptr<ClipboardRequests> requests)
      : display_(display), requests_(std::move(requests)) {
    if (getrandom(&salt_, sizeof(salt_), GRND_NONBLOCK) != sizeof(salt_)) salt_ = 0;
    Change();
  }
  ~State() {
    ResetDevice();
    requests_->Close();
    for (const auto& [source, bytes] : sources_) wl_data_source_destroy(source);
    if (manager_) wl_data_device_manager_destroy(manager_);
  }
  void SetManager(wl_data_device_manager* manager) {
    if (manager_) { wl_data_device_manager_destroy(manager); return; }
    manager_ = manager;
    MaybeDevice();
  }
  void SetSeat(wl_seat* seat) {
    if (seat_ == seat) return;
    ResetDevice();
    seat_ = seat;
    MaybeDevice();
  }
  void Focus(bool focused) {
    if (focused_ == focused) return;
    focused_ = focused;
    ++focus_epoch_;
    key_serial_ = 0;
    if (!focused_) Select(nullptr);
  }
  void Key(uint32_t serial, uint64_t document) {
    key_serial_ = serial;
    key_document_ = document;
  }
  void Pump(uint64_t document, uint64_t now) {
    document_ = document;
    now_ = now;
    std::vector<wl_data_source*> abandoned;
    for (auto& [source, publication] : sources_) {
      if (!publication.request) continue;
      const auto status = publication.commit->load();
      if (publication.Completed()) {
        publication.request = nullptr;
        publication.commit.reset();
        // Commit once. A later normal selection replacement may destroy the
        // source, but a paste already handed off keeps its copied bytes.
        DetachClipboardSourceTransfers(writes_, source);
      } else if (status == ClipboardRequests::WriteResult::kRetired ||
                 now_ >= publication.deadline || !Admit(publication.request) ||
                 wl_display_get_error(display_)) {
        abandoned.push_back(source);
      }
    }
    for (auto* source : abandoned) Cancel(this, source);
    for (auto& [request, copy] : requests_->Take()) {
      if (!Admit(request)) { request->Deny(); continue; }
      if (copy) Publish(*copy);
      else if (request->IsSequenceQuery()) request->CompleteSequence(sequence_);
      else if (request->IsWrite()) BeginCopy(request);
      else if (request->IsRead()) BeginPaste(request);
      else request->Deny();
    }
    std::array<char, kChunk> chunk;
    std::erase_if(reads_, [&](Incoming& in) {
      if (now_ >= in.deadline || in.selection != selection_ || !Admit(in.request)) {
        in.request->Deny(); return true;
      }
      const auto count = read(in.fd.value, chunk.data(), chunk.size());
      if (count < 0 && (errno == EINTR || errno == EAGAIN)) return false;
      if (count < 0) { in.request->Deny(); return true; }
      if (count > 0) { in.bytes.append(chunk.data(), count); return false; }
      auto data = in.bytes.empty() ? nullptr : CefBinaryValue::Create(in.bytes.data(), in.bytes.size());
      const size_t end = in.html ? CefString(in.bytes).length() : 0;
      if (end > UINT32_MAX || (!data && !in.bytes.empty())) in.request->Deny();
      else in.request->CompleteRead(data, {}, 0, end);
      return true;
    });
    std::erase_if(writes_, [&](Outgoing& out) {
      if (now_ >= out.deadline) return true;
      if (out.source) return false;  // Native authority has not committed.
      if (out.offset == out.bytes->size()) return true;
      const auto count = write(out.fd.value, out.bytes->data() + out.offset,
                               std::min(kChunk, out.bytes->size() - out.offset));
      if (count < 0) return errno != EINTR && errno != EAGAIN;
      out.offset += count;
      return out.offset == out.bytes->size();
    });
  }

 private:
  struct Fd {
    explicit Fd(int fd) : value(fd) {}
    Fd(Fd&& other) noexcept : value(std::exchange(other.value, -1)) {}
    Fd& operator=(Fd&& other) noexcept { std::swap(value, other.value); return *this; }
    ~Fd() { if (value >= 0) close(value); }
    int value;
  };
  struct Incoming {
    Fd fd;
    Request request;
    uint64_t selection, deadline;
    bool html;
    std::string bytes;
  };
  struct Outgoing {
    Fd fd;
    std::shared_ptr<const std::string> bytes;
    uint64_t deadline;
    wl_data_source* source;  // Non-null until authoritative native completion.
    size_t offset = 0;
  };
  struct Publication {
    std::map<std::string, std::shared_ptr<const std::string>> formats;
    Request request;
    ClipboardRequests::Commit commit;
    wl_callback* sync = nullptr;
    uint64_t deadline = 0;
    bool Completed() const {
      return !sync && (!request || commit->load() == ClipboardRequests::WriteResult::kCompleted);
    }
  };
  bool Admit(const Request& request) const {
    return device_ && focused_ && !sequence_.empty() && document_ &&
           request->GetDocumentId() == document_ && request->GetBuffer() == 0;
  }
  void Change() {
    if (!salt_) return;
    char token[33];
    // Chromium's UnguessableToken deserializer accepts uppercase hex only.
    std::snprintf(token, sizeof(token), "%016llX%016llX",
                  static_cast<unsigned long long>(salt_),
                  static_cast<unsigned long long>(++selection_));
    sequence_ = token;
  }
  void ResetDevice() {
    std::vector<wl_data_source*> pending;
    for (const auto& [source, publication] : sources_) if (publication.request) pending.push_back(source);
    for (auto* source : pending) Cancel(this, source);
    Focus(false);
    Select(nullptr);
    for (const auto& [offer, types] : pending_) wl_data_offer_destroy(offer);
    pending_.clear();
    if (device_) wl_data_device_release(std::exchange(device_, nullptr));
  }
  void MaybeDevice() {
    if (!manager_ || !seat_ || device_) return;
    device_ = wl_data_device_manager_get_data_device(manager_, seat_);
    static const wl_data_device_listener listener{
        Offer, Enter, [](void*, wl_data_device*) {},
        [](void*, wl_data_device*, uint32_t, wl_fixed_t, wl_fixed_t) {},
        [](void*, wl_data_device*) {}, Selection};
    wl_data_device_add_listener(device_, &listener, this);
  }
  void Select(wl_data_offer* offer) {
    if (!offer && !offer_) return;
    if (offer_) wl_data_offer_destroy(offer_);
    offer_ = offer;
    offered_.clear();
    if (auto node = pending_.extract(offer); node) offered_ = std::move(node.mapped());
    Change();
    requests_->Changed();
  }
  static void Offer(void* data, wl_data_device*, wl_data_offer* offer) {
    auto& s = *static_cast<State*>(data);
    s.pending_.try_emplace(offer);
    static const wl_data_offer_listener listener{Mime, nullptr, nullptr};
    wl_data_offer_add_listener(offer, &listener, &s);
  }
  static void Mime(void* data, wl_data_offer* offer, const char* mime) {
    auto& s = *static_cast<State*>(data);
    auto it = s.pending_.find(offer);
    const std::string format(Format(mime));
    if (it == s.pending_.end() || format.empty()) return;
    auto& types = it->second;
    if (format != kText) types.try_emplace(format, mime);
    else {
      // Prefer an explicit UTF-8 alias if the same owner offers both.
      auto& selected = types[format];
      if (selected.empty() || rank(mime) < rank(selected)) selected = mime;
    }
  }
  static size_t rank(std::string_view mime) {
    return std::ranges::find(kUtf8Types, mime) - std::begin(kUtf8Types);
  }
  static void Selection(void* data, wl_data_device*, wl_data_offer* offer) {
    static_cast<State*>(data)->Select(offer);
  }
  static void Enter(void* data, wl_data_device*, uint32_t serial, wl_surface*,
                    wl_fixed_t, wl_fixed_t, wl_data_offer* offer) {
    auto& s = *static_cast<State*>(data);
    if (offer && s.pending_.erase(offer)) {
      wl_data_offer_accept(offer, serial, nullptr);
      wl_data_offer_destroy(offer);
    }
  }
  void BeginPaste(Request request) {
    const auto name = request->GetRequestedFormat().ToString();
    if (name == "@types") {
      std::vector<CefString> types;
      for (const auto& [format, mime] : offered_) types.emplace_back(format);
      request->CompleteTypes(types);
      return;
    }
    const auto it = offered_.find(std::string(Format(name)));
    if (!offer_ || it == offered_.end()) { request->Deny(); return; }
    int pipe[2];
    if (pipe2(pipe, O_CLOEXEC) < 0) { request->Deny(); return; }
    Fd rx(pipe[0]), tx(pipe[1]);
    if (!Nonblocking(rx.value)) { request->Deny(); return; }
    wl_data_offer_receive(offer_, it->second.c_str(), tx.value);
    reads_.push_back({std::move(rx), std::move(request), selection_, now_ + kTransferUs,
                      it->first == "text/html", {}});
  }
  void BeginCopy(Request request) {
    // Match Chromium on Linux for a keyboard copy: the app has no cloud or
    // history sink and cannot control external clipboard managers. Never
    // export concealed data or file capabilities to the desktop selection.
    if (!key_serial_ || key_document_ != document_ || request->GetFileCount() ||
        (request->GetPrivacyFlags() & kConcealed) || !request->GetFormatCount()) {
      request->Deny(); return;
    }
    auto copy = std::make_shared<Copy>();
    copy->request = request;
    copy->serial = key_serial_;
    copy->focus_epoch = focus_epoch_;
    copy->order = copy_order_.BeginCopy();
    copy->ready = [weak = std::weak_ptr(requests_)](std::shared_ptr<Copy> value) {
      if (auto requests = weak.lock()) {
        auto request = value->request;
        requests->Post(std::move(request), std::move(value));
      }
    };
    copy->Read();
  }
  void Publish(Copy& copy) {
    auto commit = requests_->Track(copy.request);
    if (!device_ || !commit || wl_display_get_error(display_) ||
        copy.focus_epoch != focus_epoch_ || key_document_ != document_ ||
        !copy_order_.CanPublish(copy.order)) {
      copy.request->Deny(); return;
    }
    auto* source = wl_data_device_manager_create_data_source(manager_);
    if (!source) { copy.request->Deny(); return; }
    static const wl_data_source_listener listener{
        [](void*, wl_data_source*, const char*) {}, Send, Cancel, nullptr, nullptr, nullptr};
    wl_data_source_add_listener(source, &listener, this);
    auto& stored = sources_[source];
    stored.request = copy.request;
    stored.commit = std::move(commit);
    stored.deadline = now_ + kTransferUs;
    for (auto& [format, bytes] : copy.formats) {
      stored.formats.emplace(format, std::make_shared<const std::string>(std::move(bytes)));
      if (format == kText) {
        for (auto mime : kUtf8Types) wl_data_source_offer(source, mime.data());
      } else wl_data_source_offer(source, format.c_str());
    }
    wl_data_device_set_selection(device_, source, copy.serial);
    copy_order_.Published(copy.order);
    auto* sync = wl_display_sync(display_);
    if (!sync) { Cancel(this, source); return; }
    stored.sync = sync;
    static const wl_callback_listener listener_sync{Synced};
    wl_callback_add_listener(sync, &listener_sync, this);
  }
  static void Synced(void* data, wl_callback* sync, uint32_t) {
    auto& s = *static_cast<State*>(data);
    auto done = std::ranges::find_if(s.sources_, [sync](const auto& entry) { return entry.second.sync == sync; });
    wl_callback_destroy(sync);
    if (done == s.sources_.end()) return;
    auto& value = done->second;
    value.sync = nullptr;
    if (s.device_ && !wl_display_get_error(s.display_) && s.Admit(value.request) &&
        value.commit->load() == ClipboardRequests::WriteResult::kPending &&
        value.request->CompleteWrite("wayland-clipboard", s.now_)) return;
    Cancel(data, done->first);
  }
  static void Send(void* data, wl_data_source* source, const char* mime, int32_t fd) {
    auto& s = *static_cast<State*>(data);
    Fd endpoint(fd);
    const auto owner = s.sources_.find(source);
    if (owner == s.sources_.end()) return;
    auto value = owner->second.formats.find(std::string(Format(mime)));
    if (value != owner->second.formats.end() && Nonblocking(fd))
      s.writes_.push_back({std::move(endpoint), value->second, s.now_ + kTransferUs,
                           owner->second.request ? source : nullptr});
  }
  static void Cancel(void* data, wl_data_source* source) {
    auto& s = *static_cast<State*>(data);
    auto publication = s.sources_.extract(source);
    if (!publication) return;
    auto& value = publication.mapped();
    const bool completed = value.Completed();
    CancelClipboardSourceTransfers(s.writes_, source, completed);
    if (value.sync) wl_callback_destroy(value.sync);
    if (value.request && !completed) value.request->Deny();
    wl_data_source_destroy(source);
  }

  wl_display* const display_;
  const std::shared_ptr<ClipboardRequests> requests_;
  wl_data_device_manager* manager_ = nullptr;
  wl_seat* seat_ = nullptr;
  wl_data_device* device_ = nullptr;
  wl_data_offer* offer_ = nullptr;
  std::map<wl_data_offer*, Formats> pending_;
  Formats offered_;
  std::map<wl_data_source*, Publication> sources_;
  std::vector<Incoming> reads_;
  std::vector<Outgoing> writes_;
  ClipboardCopyOrder copy_order_;
  std::string sequence_;
  uint64_t salt_ = 0, selection_ = 0, focus_epoch_ = 0, document_ = 0, now_ = 0;
  uint64_t key_document_ = 0;
  uint32_t key_serial_ = 0;
  bool focused_ = false;
};

WaylandClipboard::WaylandClipboard(wl_display* display, std::shared_ptr<ClipboardRequests> requests)
    : state_(std::make_unique<State>(display, std::move(requests))) {}
WaylandClipboard::~WaylandClipboard() = default;
void WaylandClipboard::SetManager(wl_data_device_manager* manager) { state_->SetManager(manager); }
void WaylandClipboard::SetSeat(wl_seat* seat) { state_->SetSeat(seat); }
void WaylandClipboard::Focus(bool focused) { state_->Focus(focused); }
void WaylandClipboard::Key(uint32_t serial, uint64_t document) { state_->Key(serial, document); }
void WaylandClipboard::Pump(uint64_t document, uint64_t now) { state_->Pump(document, now); }

}  // namespace alloy::reference
