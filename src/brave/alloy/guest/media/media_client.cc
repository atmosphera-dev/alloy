// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/media_client.h"
#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <iterator>
#include <map>
#include <mutex>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <utility>
#include "brave/alloy/guest/media/pcm_ring.h"
#include "brave/alloy/guest/media/session_clock.h"
#include "brave/alloy/thread_name.h"
#include "media/base/channel_layout.h"
namespace alloy::guest::media {
namespace {
class Packet final : public AlloyGuestAudioPacket {
 public:
  Packet(PcmInfo info, void* mapping, std::function<void()> release)
      : info_(info), mapping_(mapping), release_(std::move(release)) {}
  uint64_t GetViewId() override { return info_.owner.view; }
  uint64_t GetDocumentId() override { return info_.owner.document; }
  uint64_t GetGeneration() override { return info_.generation; }
  uint64_t GetSequence() override { return info_.sequence; }
  uint64_t GetFirstSample() override { return info_.first_sample; }
  uint64_t GetDroppedFrames() override { return info_.dropped_frames; }
  uint64_t GetReferenceTimeUs() override { return info_.time_us; }
  int64_t GetSourceTimeUs() override { return info_.source_us; }
  uint64_t GetGapTimeUs() override { return info_.gap_us; }
  int GetSampleRate() override { return info_.rate; }
  int GetChannels() override { return info_.channels; }
  int GetChannelLayout() override { return info_.layout; }
  int GetFrames() override { return info_.frames; }
  size_t GetByteSize() override { return info_.bytes; }
  size_t ReadSamples(void* buffer, size_t count, size_t offset) override {
    if (!buffer || offset >= info_.bytes) return 0;
    count = std::min(count, info_.bytes - offset);
    memcpy(buffer, static_cast<const char*>(mapping_) + offset, count);
    return count;
  }
 private:
  ~Packet() override { munmap(mapping_, info_.bytes); release_(); }
  const PcmInfo info_;
  void* const mapping_;
  const std::function<void()> release_;
  IMPLEMENT_REFCOUNTING(Packet);
};
bool Older(Owner value, Owner current) {
  return value.document < current.document ||
      (value.document == current.document && value.generation < current.generation);
}
class State final : public ExtensionSink, public std::enable_shared_from_this<State> {
 public:
  explicit State(ExtensionEndpoint endpoint) : endpoint_(std::move(endpoint)) {}
  // The latest handler gets everything from here on, also what waited for the one
  // before. Only a call that already runs still ends there.
  bool Attach(CefRefPtr<AlloyGuestMediaHandler> handler) {
    if (!handler) return false;
    {
      std::lock_guard lock(mutex_);
      if (retired_) return false;
      next_handler_ = std::move(handler);
      if (attached_) {
        tasks_.push_back([] {});  // Lets the handler before go soon.
        cv_.notify_one();
        return true;
      }
      attached_ = true;
      TakeHandlerLocked();
    }
    if (!endpoint_.attach(Feature::kMedia, shared_from_this())) {
      std::lock_guard lock(mutex_);
      retired_ = done_ = true; handler_ = next_handler_ = nullptr;
      return false;
    }
    std::thread([self = shared_from_this()] { self->Run(); }).detach();
    return true;
  }
  bool Start(CefRefPtr<AlloyGuestMediaHandler> handler, int rate, int layout,
               int frames, uint32_t slots, uint64_t budget) {
    if (!handler || rate <= 0 || layout < 0 || layout > ::media::CHANNEL_LAYOUT_MAX ||
        !slots || !budget) return false;
    int channels = ::media::ChannelLayoutToChannelCount(static_cast<::media::ChannelLayout>(layout));
    size_t extent = 0;
    if (!PcmBytes(channels, frames, &extent) || slots > budget / extent) return false;
    // Commands of two threads must reach the guest in the order in which they took effect.
    std::lock_guard command(command_mutex_);
    uint64_t capture = 0;
    {
      std::lock_guard lock(mutex_);
      if (capturing_ || retired_ || next_capture_ > kPcmMaxCapture) return false;
      capturing_ = true; capture = capture_ = next_capture_++;
      slots_ = slots; budget_ = budget; extent_ = extent;
      rate_ = rate; layout_ = layout; channels_ = channels; frames_ = frames;
    }
    if (!Attach(std::move(handler))) return false;
    std::string payload;
    PackFields({std::to_string(rate), std::to_string(layout), std::to_string(frames),
                std::to_string(slots), std::to_string(budget), std::to_string(capture)}, &payload);
    std::weak_ptr<State> weak = shared_from_this();
    if (!endpoint_.call(Feature::kMedia, "start", std::move(payload),
        [weak, capture](ProviderResult result, uint64_t, std::string) {
          if (auto self = weak.lock()) self->CompleteStart(capture, result);
        })) {
      Retire(); return false;
    }
    return true;
  }
  bool Stop() {
    std::lock_guard command(command_mutex_);
    std::map<uint64_t, Pending> abandoned;
    uint64_t capture = 0;
    {
      std::lock_guard lock(mutex_);
      if (!capturing_ || retired_) return false;
      capturing_ = false; capture = capture_;
      abandoned.swap(pending_);
    }
    for (const auto& [token, pending] : abandoned) Released(pending.info);
    return endpoint_.call(Feature::kMedia, "stop", {},
        [weak = weak_from_this(), capture](ProviderResult result, uint64_t, std::string dropped) {
          auto self = weak.lock();
          uint64_t frames = 0;
          if (self && result == ProviderResult::kOk && ParseUnsigned(dropped, &frames))
            self->CompleteStop(capture, frames);
        });
  }
  bool Synchronize() {
    { std::lock_guard lock(mutex_); if (!attached_ || retired_) return false; }
    const uint64_t sent = AppTimeUs();
    std::weak_ptr<State> weak = shared_from_this();
    return endpoint_.call(Feature::kMedia, "clock", {},
        [weak, sent](ProviderResult result, uint64_t guest_send, std::string text) {
      const uint64_t received = AppTimeUs();
      auto self = weak.lock();
      if (!self) return;
      uint64_t guest_receive = 0;
      std::lock_guard lock(self->mutex_);
      if (self->retired_) return;
      std::optional<ClockSample> sample;
      if (result == ProviderResult::kOk && ParseUnsigned(text, &guest_receive))
        sample = self->mapping_.Observe(sent, guest_receive, guest_send, received);
      self->tasks_.push_back([self, sample] {
        if (sample) self->handler_->OnClockSample(sample->offset_us, sample->uncertainty_us,
                                                  sample->generation);
        else self->handler_->OnClockSample(0, 0, 0);
      });
      self->cv_.notify_one();
    });
  }
  void Event(Owner owner, std::string operation, std::string payload) override {
    if (operation == "pcm") { Accept(owner, payload, nullptr); return; }
    if (operation != "state") { Unavailable(); return; }
    std::vector<std::string> fields;
    uint64_t dropped = 0, capture = 0;
    if (!UnpackFields(payload, 3, &fields) || !ParseUnsigned(fields[1], &dropped) ||
        !ParseUnsigned(fields[2], &capture) ||
        (fields[0] != "configured" && fields[0] != "started" && fields[0] != "stopped" &&
         fields[0] != "error" && fields[0] != "gap")) { Unavailable(); return; }
    std::lock_guard lock(mutex_);
    if (retired_ || owner != owner_) return;
    if (fields[0] == "configured") {
      tasks_.push_back([this, capture, dropped] {
        if (Current(capture)) handler_->OnStreamState("configured", dropped);
      });
    } else {
      // State is a mailbox, not an unbounded history while an app callback
      // stalls. Keep errors separately so recovery cannot conceal a failure.
      auto& value = fields[0] == "error" ? error_state_ : latest_state_;
      const bool queued = value.has_value();
      value = CaptureState{fields[0], dropped, capture};
      if (!queued) tasks_.push_back([this, error = fields[0] == "error"] {
        std::optional<CaptureState> state;
        {
          std::lock_guard guard(mutex_);
          state = std::exchange(error ? error_state_ : latest_state_, std::nullopt);
        }
        if (state && Current(state->capture)) handler_->OnStreamState(state->name, state->dropped);
      });
    }
    cv_.notify_one();
  }
  void Resource(stream::Resource resource) override {
    ExtensionRequest request;
    PcmInfo info;
    if (!UnpackExtension(resource.envelope.payload, &request) ||
        request.feature != Feature::kMedia || request.operation != "pcm" ||
        resource.handles.size() != 1 ||
        !UnpackPcm(resource.envelope.owner, request.payload, &info) || request.id != info.token) {
      Unavailable(); return;
    }
    Accept(resource.envelope.owner, request.payload, &resource);
  }
  void OwnerChanged(Owner owner) override {
    std::vector<PcmInfo> release;
    {
      std::lock_guard lock(mutex_);
      if (Older(owner, owner_)) return;
      owner_ = owner;
      for (auto it = pending_.begin(); it != pending_.end();) {
        if (Older(it->second.info.owner, owner)) {
          release.push_back(it->second.info); it = pending_.erase(it);
        } else ++it;
      }
    }
    for (const auto& info : release) Released(info);
  }
  void ViewRetired(uint64_t) override {}
  void Retire() override {
    std::map<uint64_t, Pending> abandoned;
    {
      std::lock_guard lock(mutex_);
      if (retired_) return;
      retired_ = true; abandoned.swap(pending_); cv_.notify_one();
    }
  }
  void Wait() override {
    std::unique_lock lock(mutex_);
    cv_.wait(lock, [this] { return done_; });
  }
 private:
  struct Pending {
    PcmInfo info;
    std::string description;
    bool announced = false;
    base::ScopedFD handle;
  };
  struct CaptureState {
    std::string name;
    uint64_t dropped = 0;
    uint64_t capture = 0;
  };
  // What a stopped capture still sends is for nobody.
  bool CurrentLocked(uint64_t capture) const {
    return !retired_ && capturing_ && capture == capture_;
  }
  bool Current(uint64_t capture) {
    std::lock_guard lock(mutex_);
    return CurrentLocked(capture);
  }
  void CompleteStart(uint64_t capture, ProviderResult result) {
    if (result != ProviderResult::kOk) Unavailable(capture);
  }
  // The guest has ended the native capture. A start since then has taken over.
  void CompleteStop(uint64_t capture, uint64_t dropped) {
    std::lock_guard lock(mutex_);
    if (retired_ || capture != capture_) return;
    tasks_.push_back([this, capture, dropped] {
      bool last;
      { std::lock_guard guard(mutex_); last = !retired_ && !capturing_ && capture == capture_; }
      if (last) handler_->OnStreamState("stopped", dropped);
    });
    cv_.notify_one();
  }
  // Handlers are used and let go on the media sequence.
  void TakeHandler() {
    CefRefPtr<AlloyGuestMediaHandler> previous = handler_;
    std::lock_guard lock(mutex_);
    TakeHandlerLocked();
  }
  void TakeHandlerLocked() {
    if (next_handler_) handler_ = std::exchange(next_handler_, nullptr);
  }
  // A fault of |capture| is told only while that is the capture of now, also after
  // it has waited. Without one it is a fault of the connection.
  void Unavailable(std::optional<uint64_t> capture = std::nullopt) {
    std::lock_guard lock(mutex_);
    if (retired_ || (capture && !CurrentLocked(*capture))) return;
    const bool queued = connection_fault_ || capture_fault_;
    if (capture) capture_fault_ = capture;
    else connection_fault_ = true;
    if (queued) return;
    tasks_.push_back([this] {
      bool tell;
      {
        std::lock_guard guard(mutex_);
        const auto fault = std::exchange(capture_fault_, std::nullopt);
        tell = std::exchange(connection_fault_, false) || (fault && CurrentLocked(*fault));
      }
      if (tell) handler_->OnUnavailable();
    });
    cv_.notify_one();
  }
  void Released(PcmInfo info) {
    {
      std::lock_guard lock(mutex_);
      if (!live_.erase(info.token) || retired_) return;
    }
    endpoint_.release(Feature::kMedia, info.owner, std::to_string(info.token));
  }
  // A fault of a capture that has ended is for nobody.
  void Refuse(const PcmInfo& info) {
    Released(info);
    Unavailable(PcmCapture(info.token));
  }
  void Accept(Owner owner, const std::string& description, stream::Resource* resource) {
    PcmInfo info;
    if (!UnpackPcm(owner, description, &info)) { Unavailable(); return; }
    size_t extent = 0;  // Of its own capture: another one can begin meanwhile.
    base::ScopedFD handle;
    bool stale = false, declined = false;
    {
      std::lock_guard lock(mutex_);
      if (retired_) return;
      uint64_t& last = resource ? last_resource_ : last_announcement_;
      const bool late = info.token <= last;
      last = std::max(last, info.token);
      auto found = pending_.find(info.token);
      if (found == pending_.end()) {
        // Never mistake a duplicate lane message for permission to return
        // a retained packet. Untracked rejected tokens, however, still owe
        // the producer its original slot.
        if (live_.contains(info.token)) return;
        declined = late || info.token <= last_seen_ ||
            info.rate != rate_ || info.channels != channels_ || info.layout != layout_ ||
            info.frames > frames_ || info.bytes > extent_ ||
            !CurrentLocked(PcmCapture(info.token)) || LiveLocked() >= slots_ ||
            LiveLocked() >= budget_ / extent_;
        last_seen_ = std::max(last_seen_, info.token);
        if (!declined) {
          live_.emplace(info.token, true);
          Pending pending; pending.info = info; pending.description = description;
          found = pending_.emplace(info.token, std::move(pending)).first;
        }
      }
      if (!declined) {
        auto& pending = found->second;
        if (pending.info.owner != owner || pending.description != description) return;
        if (resource) {
          if (pending.handle.is_valid()) return;
          pending.handle = std::move(resource->handles[0]);
        } else {
          if (pending.announced) return;
          pending.announced = true;
        }
        stale = late || Older(owner, owner_);
        if (!stale && (!pending.announced || !pending.handle.is_valid())) return;
        handle = std::move(pending.handle);
        extent = extent_;
        pending_.erase(found);
      }
    }
    if (declined) { endpoint_.release(Feature::kMedia, info.owner, std::to_string(info.token)); return; }
    if (stale) { Released(info); return; }
    struct stat stat = {};
    constexpr int seals = F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE | F_SEAL_SEAL;
    int actual = handle.is_valid() ? fcntl(handle.get(), F_GET_SEALS) : -1;
    if (!handle.is_valid() || fstat(handle.get(), &stat) || !S_ISREG(stat.st_mode) ||
        stat.st_size < 0 || static_cast<uint64_t>(stat.st_size) != extent ||
        actual < 0 || (actual & seals) != seals) {
      Refuse(info); return;
    }
    void* mapping = mmap(nullptr, info.bytes, PROT_READ, MAP_SHARED, handle.get(), 0);
    if (mapping == MAP_FAILED) { Refuse(info); return; }
    std::weak_ptr<State> weak = shared_from_this();
    CefRefPtr<AlloyGuestAudioPacket> packet = new Packet(info, mapping, [weak, info] {
      if (auto self = weak.lock()) self->Released(info);
    });
    std::lock_guard lock(mutex_);
    if (retired_) return;
    tasks_.push_back([this, owner, packet, capture = PcmCapture(info.token)] {
      bool current;
      { std::lock_guard lock(mutex_); current = CurrentLocked(capture) && owner == owner_; }
      if (current) handler_->OnAudioPacket(packet);
    });
    cv_.notify_one();
  }
  // Packets of this capture that are out. Those that the app keeps from an earlier
  // one have their own memory.
  size_t LiveLocked() const {
    return std::distance(live_.lower_bound(capture_ << kPcmPacketBits), live_.end());
  }
  void Run() {
    ALLOY_NAME_THIS_THREAD("AlloyMedia");
    for (;;) {
      std::function<void()> task;
      std::deque<std::function<void()>> abandoned;
      {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [this] { return retired_ || !tasks_.empty(); });
        if (retired_) abandoned.swap(tasks_);
        else { task = std::move(tasks_.front()); tasks_.pop_front(); }
      }
      if (!task) break;
      TakeHandler();
      task();
    }
    TakeHandler();
    handler_->OnClosed(); handler_ = nullptr;
    std::lock_guard lock(mutex_); done_ = true; cv_.notify_all();
  }
  const ExtensionEndpoint endpoint_;
  std::mutex command_mutex_;  // Taken before |mutex_|; never by a callback of the guest.
  std::mutex mutex_;
  std::condition_variable cv_;
  uint64_t capture_ = 0, next_capture_ = 0;
  bool capturing_ = false;  // From Start() to Stop(), whatever the guest does yet.
  bool attached_ = false, retired_ = false, done_ = false;
  bool connection_fault_ = false;
  std::optional<uint64_t> capture_fault_;
  std::optional<CaptureState> latest_state_, error_state_;
  uint32_t slots_ = 0;
  uint64_t budget_ = 0, last_resource_ = 0, last_announcement_ = 0;
  uint64_t last_seen_ = 0;
  size_t extent_ = 0;
  int rate_ = 0, layout_ = 0, channels_ = 0, frames_ = 0;
  Owner owner_;
  ClockMapping mapping_;
  CefRefPtr<AlloyGuestMediaHandler> handler_, next_handler_;
  std::deque<std::function<void()>> tasks_;
  std::map<uint64_t, Pending> pending_;
  std::map<uint64_t, bool> live_;
};
class Client final : public AlloyGuestMedia {
 public:
  explicit Client(ExtensionEndpoint endpoint) : state_(std::make_shared<State>(std::move(endpoint))) {}
  bool Start(CefRefPtr<AlloyGuestMediaHandler> handler, int rate, int layout,
               int frames, uint32_t slots, uint64_t budget) override {
    return state_->Start(std::move(handler), rate, layout, frames, slots, budget);
  }
  bool Attach(CefRefPtr<AlloyGuestMediaHandler> handler) override {
    return state_->Attach(std::move(handler));
  }
  bool Stop() override { return state_->Stop(); }
  bool SynchronizeClock() override { return state_->Synchronize(); }
  uint64_t GetAppTimeUs() override { return AppTimeUs(); }
 private:
  const std::shared_ptr<State> state_;
  IMPLEMENT_REFCOUNTING(Client);
};
}  // namespace
CefRefPtr<AlloyGuestMedia> MakeClient(ExtensionEndpoint endpoint) {
  return new Client(std::move(endpoint));
}
}  // namespace alloy::guest::media
