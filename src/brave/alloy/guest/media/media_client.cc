// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/media_client.h"
#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <utility>
#include "brave/alloy/guest/media/pcm_ring.h"
#include "brave/alloy/guest/media/session_clock.h"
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
  bool Start(CefRefPtr<AlloyGuestMediaHandler> handler, int rate, int layout,
               int frames, uint32_t slots, uint64_t budget) {
    if (!handler || rate <= 0 || layout < 0 || layout > ::media::CHANNEL_LAYOUT_MAX ||
        !slots || !budget) return false;
    int channels = ::media::ChannelLayoutToChannelCount(static_cast<::media::ChannelLayout>(layout));
    size_t extent = 0;
    if (!PcmBytes(channels, frames, &extent) || slots > budget / extent) return false;
    {
      std::lock_guard lock(mutex_);
      if (started_ || retired_) return false;
      started_ = true; handler_ = std::move(handler);
      slots_ = slots; budget_ = budget; extent_ = extent;
      rate_ = rate; layout_ = layout; channels_ = channels; frames_ = frames;
    }
    if (!endpoint_.attach(Feature::kMedia, shared_from_this())) {
      std::lock_guard lock(mutex_);
      retired_ = done_ = true; handler_ = nullptr;
      return false;
    }
    std::thread([self = shared_from_this()] { self->Run(); }).detach();
    std::string payload;
    PackFields({std::to_string(rate), std::to_string(layout), std::to_string(frames),
                std::to_string(slots), std::to_string(budget)}, &payload);
    std::weak_ptr<State> weak = shared_from_this();
    if (!endpoint_.call(Feature::kMedia, "start", std::move(payload),
        [weak](ProviderResult result, uint64_t, std::string) {
          if (auto self = weak.lock()) self->CompleteStart(result);
        })) {
      Retire(); return false;
    }
    return true;
  }
  bool Synchronize() {
    { std::lock_guard lock(mutex_); if (!started_ || retired_) return false; }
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
    uint64_t dropped = 0;
    if (!UnpackFields(payload, 2, &fields) || !ParseUnsigned(fields[1], &dropped) ||
        (fields[0] != "configured" && fields[0] != "started" && fields[0] != "stopped" &&
         fields[0] != "error" && fields[0] != "gap")) { Unavailable(); return; }
    std::lock_guard lock(mutex_);
    if (retired_ || owner != owner_) return;
    if (fields[0] == "configured") {
      tasks_.push_back([this, dropped] { handler_->OnStreamState("configured", dropped); });
    } else {
      // State is a mailbox, not an unbounded history while an app callback
      // stalls. Keep errors separately so recovery cannot conceal a failure.
      auto& value = fields[0] == "error" ? error_state_ : latest_state_;
      const bool queued = value.has_value();
      value = std::make_pair(fields[0], dropped);
      if (!queued) tasks_.push_back([this, error = fields[0] == "error"] {
        std::optional<std::pair<std::string, uint64_t>> state;
        {
          std::lock_guard guard(mutex_);
          state = std::exchange(error ? error_state_ : latest_state_, std::nullopt);
        }
        if (state) handler_->OnStreamState(state->first, state->second);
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
  void CompleteStart(ProviderResult result) {
    if (result != ProviderResult::kOk) Unavailable();
  }
  void Unavailable() {
    std::lock_guard lock(mutex_);
    if (retired_) return;
    if (unavailable_queued_) return;
    unavailable_queued_ = true;
    tasks_.push_back([this] {
      { std::lock_guard guard(mutex_); unavailable_queued_ = false; }
      handler_->OnUnavailable();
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
  void Accept(Owner owner, const std::string& description, stream::Resource* resource) {
    PcmInfo info;
    if (!UnpackPcm(owner, description, &info)) { Unavailable(); return; }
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
            info.frames > frames_ || info.bytes > extent_ || live_.size() >= slots_ ||
            live_.size() >= budget_ / extent_;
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
        pending_.erase(found);
      }
    }
    if (declined) { endpoint_.release(Feature::kMedia, info.owner, std::to_string(info.token)); return; }
    if (stale) { Released(info); return; }
    struct stat stat = {};
    constexpr int seals = F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE | F_SEAL_SEAL;
    int actual = handle.is_valid() ? fcntl(handle.get(), F_GET_SEALS) : -1;
    if (!handle.is_valid() || fstat(handle.get(), &stat) || !S_ISREG(stat.st_mode) ||
        stat.st_size < 0 || static_cast<uint64_t>(stat.st_size) != extent_ ||
        actual < 0 || (actual & seals) != seals) {
      Released(info); Unavailable(); return;
    }
    void* mapping = mmap(nullptr, info.bytes, PROT_READ, MAP_SHARED, handle.get(), 0);
    if (mapping == MAP_FAILED) { Released(info); Unavailable(); return; }
    std::weak_ptr<State> weak = shared_from_this();
    CefRefPtr<AlloyGuestAudioPacket> packet = new Packet(info, mapping, [weak, info] {
      if (auto self = weak.lock()) self->Released(info);
    });
    std::lock_guard lock(mutex_);
    if (retired_) return;
    tasks_.push_back([this, owner, packet] {
      bool current;
      { std::lock_guard lock(mutex_); current = !retired_ && owner == owner_; }
      if (current) handler_->OnAudioPacket(packet);
    });
    cv_.notify_one();
  }
  void Run() {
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
      task();
    }
    handler_->OnClosed(); handler_ = nullptr;
    std::lock_guard lock(mutex_); done_ = true; cv_.notify_all();
  }
  const ExtensionEndpoint endpoint_;
  std::mutex mutex_;
  std::condition_variable cv_;
  bool started_ = false, retired_ = false, done_ = false;
  bool unavailable_queued_ = false;
  std::optional<std::pair<std::string, uint64_t>> latest_state_, error_state_;
  uint32_t slots_ = 0;
  uint64_t budget_ = 0, last_resource_ = 0, last_announcement_ = 0;
  uint64_t last_seen_ = 0;
  size_t extent_ = 0;
  int rate_ = 0, layout_ = 0, channels_ = 0, frames_ = 0;
  Owner owner_;
  ClockMapping mapping_;
  CefRefPtr<AlloyGuestMediaHandler> handler_;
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
