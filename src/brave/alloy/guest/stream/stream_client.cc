// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/stream/stream_client.h"

#include <cmath>
#include <condition_variable>
#include <deque>
#include <map>
#include <limits>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include "base/strings/string_number_conversions.h"
#include "brave/alloy/guest/stream/callback_queue.h"
#include "brave/alloy/guest/stream/lease.h"
#include "brave/alloy/guest/media/gpu_lease.h"
#include "brave/alloy/guest/stream/input.h"
#include "brave/alloy/guest/stream/presentation_timing.h"
#include "brave/alloy/guest/session/view_referee.h"
#include "brave/alloy/thread_name.h"
#include "cef/include/alloy/alloy_guest_session.h"
#include <atomic>

namespace alloy::guest::stream {
namespace {
bool Older(const Owner& value, const Owner& current) {
  return value.document < current.document ||
      (value.document == current.document && value.generation < current.generation);
}
class Popup final : public AlloyGuestPopup {
 public:
  using Decision = std::function<bool(bool, int, int, double, CefRefPtr<AlloyGuestViewHandler>)>;
  Popup(uint64_t id, Decision decision) : id_(id), decision_(std::move(decision)) {}
  uint64_t GetId() override { return id_; }
  bool Attach(int width, int height, double scale, CefRefPtr<AlloyGuestViewHandler> handler) override {
    if (!handler || width <= 0 || height <= 0 || !std::isfinite(scale) || scale <= 0 || decided_.exchange(true)) return false;
    return decision_(true, width, height, scale, std::move(handler));
  }
  void Deny() override { if (!decided_.exchange(true)) decision_(false, 0, 0, 1, nullptr); }
 private:
  const uint64_t id_;
  const Decision decision_;
  std::atomic<bool> decided_{false};
  IMPLEMENT_REFCOUNTING(Popup);
};
class State final : public ExtensionSink, public std::enable_shared_from_this<State> {
 public:
  State(ExtensionEndpoint endpoint, ViewAdoption adopt, GpuFrameImport import, media::FenceProbe probe)
      : endpoint_(std::move(endpoint)), adopt_(std::move(adopt)), gpu_import_(import),
        gpu_probe_(std::move(probe)), referee_(endpoint_.referee ? endpoint_.referee() : nullptr) {}
  bool Start(CefRefPtr<AlloyGuestStreamHandler> handler, uint32_t slots, uint64_t budget) {
    if (!referee_ || !handler || !slots || !budget || slots > budget / 4) return false;
    {
      std::lock_guard lock(mutex_);
      if (started_ || retired_) return false;
      started_ = true;
      handler_ = std::move(handler); slots_ = slots; budget_ = budget;
    }
    if (!endpoint_.attach(Feature::kStream, shared_from_this())) {
      std::lock_guard lock(mutex_);
      retired_ = done_ = true;
      handler_ = nullptr;
      return false;
    }
    std::thread([self = shared_from_this()] { self->Run(); }).detach();
    std::string payload;
    PackFields({std::to_string(slots), std::to_string(budget)}, &payload);
    if (!Call("start", std::move(payload))) {
      Retire();
      return false;
    }
    return true;
  }
  bool Call(std::string operation, std::string payload) {
    {
      std::lock_guard lock(mutex_);
      if (!started_ || retired_) return false;
    }
    std::weak_ptr<State> weak = shared_from_this();
    return endpoint_.call(Feature::kStream, std::move(operation), std::move(payload),
        [weak](ProviderResult result, uint64_t, std::string) {
      if (result != ProviderResult::kOk && result != ProviderResult::kCancelled && result != ProviderResult::kRetired)
        if (auto self = weak.lock()) self->Unavailable();
    });
  }
  uint64_t Send(const CefString& source, uint64_t document, uint64_t generation,
                uint64_t surface, uint64_t capture, const std::string& kind,
                CefRefPtr<CefDictionaryValue> details,
                std::shared_ptr<const base::ScopedFD> revocation = {}) {
    if (source.empty() || !generation || surface > 1) return 0;
    const std::string json = WriteDetails(details);
    if (json.empty()) return 0;
    std::lock_guard lock(mutex_);
    if (!started_ || retired_) return 0;
    InteractionData input{0, document, generation, surface, capture, 0,
                           source.ToString(), kind, {}, json};
    Owner original = owner_;
    original.document = document;
    if (revocation)
      return endpoint_.transient_interact(Feature::kStream, original, kGuardedInputOperation,
                                         std::move(input), std::move(revocation));
    return endpoint_.interact(Feature::kStream, original, "input", std::move(input));
  }
  bool IsInputEpochCurrent(uint64_t view, uint64_t document, uint64_t generation) {
    std::lock_guard lock(mutex_);
    return started_ && owner_.view == view && owner_.document == document && Current(owner_, generation);
  }
  bool HasFrame(const AlloyGuestFrame* frame) const { return membership_->Contains(frame); }
  bool Timing(uint64_t document, uint64_t generation, const PresentationTiming& sample) {
    if (!sample.Valid(std::numeric_limits<uint64_t>::max())) return false;
    std::string payload;
    if (!PackFields({std::to_string(generation), std::to_string(sample.epoch),
        std::to_string(sample.reference), std::to_string(sample.ready), std::to_string(sample.selected),
        std::to_string(sample.submitted), std::to_string(sample.latched), std::to_string(sample.presented),
        std::to_string(sample.refresh_ns), std::to_string(sample.uncertainty)}, &payload)) return false;
    std::optional<TimingCall> call;
    ViewReferee::Ticket superseded = 0;
    {
      std::lock_guard lock(mutex_);
      if (!started_ || document != owner_.document || !Current(owner_, generation)) return false;
      if (!CanQueueTiming(active_timing_, generation, sample) ||
          !CanQueueTiming(pending_timing_, generation, sample)) return false;
      const auto id = ++timing_ticket_;
      std::weak_ptr<State> weak = shared_from_this();
      const auto ticket = referee_->Admit({owner_, generation, ViewReferee::Kind::kTiming, id},
          [weak, id](ViewReferee::Outcome) {
            if (auto self = weak.lock()) self->TimingComplete(id);
          });
      if (!ticket) return false;
      TimingCall next{owner_, generation, sample.epoch, sample.clear(), std::move(payload), id, ticket};
      if (active_timing_) {
        if (pending_timing_) superseded = pending_timing_->ticket;
        pending_timing_ = std::move(next);
      } else {
        active_timing_ = next;
        call = std::move(next);
      }
    }
    if (superseded) referee_->Resolve(superseded, ViewReferee::Outcome::kRetired);
    return !call || SendTiming(std::move(*call));
  }
  void Event(Owner owner, std::string operation, std::string payload) override {
    if (operation == "native-frame-clock") {
      std::vector<std::string> fields; uint64_t values[6] = {};
      if (!UnpackFields(payload, 6, &fields)) { Unavailable(); return; }
      for (unsigned i = 0; i < 6; ++i)
        if (!ParseUnsigned(fields[i], &values[i])) { Unavailable(); return; }
      if (values[2] > 1) { Unavailable(); return; }
      ViewReferee::Ticket ticket = 0;
      {
        std::lock_guard lock(mutex_);
        if (!Current(owner, values[0])) return;
        TimingReceipt receipt{owner, values[0], values[1], values[2] != 0,
                              values[3], values[4], values[5]};
        if (timing_receipt_) {
          *timing_receipt_ = receipt;
          return;
        }
        timing_receipt_ = std::make_shared<TimingReceipt>(receipt);
        std::weak_ptr<State> weak = shared_from_this();
        ticket = referee_->Admit({owner, values[0], ViewReferee::Kind::kTiming, ++timing_ticket_},
            [weak, receipt = timing_receipt_](ViewReferee::Outcome outcome) {
              if (auto self = weak.lock()) self->QueueTimingReceipt(receipt, outcome);
            });
      }
      referee_->Resolve(ticket, ViewReferee::Outcome::kDelivered);
    } else if (operation == "configured") {
      HandleConfigured(owner, payload);
    } else if (operation == kObserveCpuOperation) {
      HandleCpuRearm(owner, payload);
    } else if (operation == "window-open") {
      std::vector<std::string> outer, fields;
      uint64_t id = 0; int values[6] = {};
      if (!UnpackFields(payload, 2, &outer) || !ParseUnsigned(outer[0], &id) ||
          !UnpackFields(outer[1], 8, &fields)) { Unavailable(); return; }
      for (int i = 0; i < 6; ++i)
        if (!base::StringToInt(fields[i + 2], &values[i])) { Unavailable(); return; }
      CefRect rectangle(values[2], values[3], values[4], values[5]);
      std::weak_ptr<State> weak = shared_from_this();
      CefRefPtr<AlloyGuestPopup> popup = new Popup(id,
          [weak, id](bool allow, int width, int height, double scale, CefRefPtr<AlloyGuestViewHandler> handler) {
        auto self = weak.lock();
        return self && self->DecideWindow(id, allow, width, height, scale, std::move(handler));
      });
      std::lock_guard lock(mutex_);
      if (retired_ || owner != owner_ || windows_.contains(id)) return;
      windows_.emplace(id, Window{owner, false});
      tasks_.push_back([this, id, popup, url = fields[0], name = fields[1], rectangle,
                        disposition = values[0], gesture = values[1] != 0] {
        {
          std::lock_guard guard(mutex_);
          auto found = windows_.find(id);
          if (retired_ || found == windows_.end()) return;
          found->second.announced = true;
        }
        handler_->OnWindowOpen(popup, url, name, disposition, gesture, rectangle);
      });
      cv_.notify_one();
    } else if (operation == kInteractionOperation) {
      InteractionData input;
      if (!UnpackInteraction(payload, &input) || input.outcome.empty()) { Unavailable(); return; }
      std::lock_guard lock(mutex_);
      if (retired_) return;
      QueueInteraction(owner, std::move(input));
    } else if (operation == "popup") {
      std::vector<std::string> fields;
      uint64_t generation = 0; int values[5] = {};
      if (!UnpackFields(payload, 7, &fields) || !ParseUnsigned(fields[0], &generation)) { Unavailable(); return; }
      for (int i = 0; i < 5; ++i)
        if (!base::StringToInt(fields[i + 1], &values[i])) { Unavailable(); return; }
      CefRect rectangle(values[1], values[2], values[3], values[4]);
      if ((values[0] != 0 && values[0] != 1) || rectangle.width < 0 || rectangle.height < 0 || fields[6] != "DIP") {
        Unavailable(); return;
      }
      std::lock_guard lock(mutex_);
      if (retired_ || owner != owner_ || generation != generation_) return;
      tasks_.push_back([this, generation, rectangle, show = values[0] != 0] {
        handler_->OnPopup(show, rectangle, generation);
      });
      cv_.notify_one();
    } else if (operation == "cursor") {
      std::vector<std::string> fields;
      uint64_t generation = 0; int values[5] = {}; double scale = 0;
      if (!UnpackFields(payload, 8, &fields) || !ParseUnsigned(fields[0], &generation) ||
          !base::StringToDouble(fields[6], &scale) || !std::isfinite(scale) || scale <= 0) { Unavailable(); return; }
      for (int i = 0; i < 5; ++i)
        if (!base::StringToInt(fields[i + 1], &values[i])) { Unavailable(); return; }
      size_t stride = 0, bytes = 0;
      if (values[0] < 0 || values[0] >= CT_NUM_VALUES ||
          ((values[0] == CT_CUSTOM) != !fields[7].empty()) ||
          (!fields[7].empty() && (!FrameBytes(values[1], values[2], &stride, &bytes) ||
             bytes != fields[7].size() || values[3] < 0 || values[4] < 0 ||
             values[3] >= values[1] || values[4] >= values[2]))) { Unavailable(); return; }
      auto pixels = fields[7].empty() ? nullptr : CefBinaryValue::Create(fields[7].data(), fields[7].size());
      std::lock_guard lock(mutex_);
      if (retired_ || owner != owner_ || generation != generation_) return;
      QueueLatest(tasks_, CallbackStateKind::kCursor, [this, generation, pixels, scale, type = values[0], width = values[1], height = values[2],
                        hx = values[3], hy = values[4]] {
        handler_->OnCursor(type, pixels, width, height, hx, hy, scale, generation);
      });
      cv_.notify_one();
    } else if (operation == "ime-bounds") {
      std::vector<std::string> fields;
      uint64_t generation = 0;
      if (!UnpackFields(payload, 2, &fields) || !ParseUnsigned(fields[0], &generation)) { Unavailable(); return; }
      auto data = ParseDetails(fields[1]);
      auto range = data ? data->GetList("selection") : nullptr;
      auto rectangles = data ? data->GetList("bounds") : nullptr;
      if (!range || range->GetSize() != 2 || !rectangles ||
          range->GetType(0) != VTYPE_INT || range->GetType(1) != VTYPE_INT ||
          !((range->GetInt(0) == -1 && range->GetInt(1) == -1) ||
            (range->GetInt(0) >= 0 && range->GetInt(1) >= 0))) { Unavailable(); return; }
      CefRange selection(range->GetInt(0), range->GetInt(1));
      std::vector<CefRect> bounds;
      for (size_t i = 0; i < rectangles->GetSize(); ++i) {
        auto rectangle = rectangles->GetList(i);
        if (!rectangle || rectangle->GetSize() != 4) { Unavailable(); return; }
        for (size_t j = 0; j < 4; ++j) if (rectangle->GetType(j) != VTYPE_INT) { Unavailable(); return; }
        if (rectangle->GetInt(2) < 0 || rectangle->GetInt(3) < 0) { Unavailable(); return; }
        bounds.emplace_back(rectangle->GetInt(0), rectangle->GetInt(1), rectangle->GetInt(2), rectangle->GetInt(3));
      }
      std::lock_guard lock(mutex_);
      if (retired_ || owner != owner_ || generation != generation_) return;
      QueueLatest(tasks_, CallbackStateKind::kImeBounds,
          [this, selection, bounds, generation] { handler_->OnImeBounds(selection, bounds, generation); });
      cv_.notify_one();
    } else if (operation == "frame") {
      Accept(owner, payload, nullptr);
    } else {
      Unavailable();
    }
  }
  void Resource(stream::Resource resource) override {
    ExtensionRequest request;
    FrameInfo info;
    if (!UnpackExtension(resource.envelope.payload, &request) ||
        request.feature != Feature::kStream || request.operation != "frame" ||
        !UnpackFrame(resource.envelope.owner, request.payload, &info) || request.id != info.token ||
        resource.handles.size() != (info.gpu.planes.empty() ? 1 : info.gpu.planes.size() + 1)) {
      Unavailable();
      return;
    }
    Accept(resource.envelope.owner, request.payload, &resource);
  }
  void OwnerChanged(Owner owner) override {
    uint64_t generation = 0;
    {
      std::lock_guard lock(mutex_);
      if (retired_ || revoked_ || Older(owner, owner_)) return;
      if (owner != owner_) {
        DetachTimingReceipt();
        cpu_observation_ = {};
      }
      owner_ = owner;
      generation = generation_;
      for (auto found = windows_.begin(); found != windows_.end();) {
        if (found->second.owner != owner) {
          if (found->second.announced) QueueWindowRetired(found->first, "owner-retired");
          found = windows_.erase(found);
        } else { ++found; }
      }
    }
    referee_->Advance(owner, generation, true);
  }
  void ViewRetired(uint64_t view) override {
    std::lock_guard lock(mutex_);
    auto found = windows_.find(view);
    if (retired_ || found == windows_.end()) return;
    if (found->second.announced) QueueWindowRetired(view, "child-closed");
    windows_.erase(found);
  }
  void Revoke() override {
    {
      std::lock_guard lock(mutex_);
      if (retired_ || revoked_) return;
      revoked_ = true;
      DetachTimingReceipt();
    }
    referee_->BeginClose(true);
  }
  void Retire() override {
    std::shared_ptr<media::GpuRetirements> gpu;
    if (referee_) referee_->BeginClose(true);
    {
      std::lock_guard lock(mutex_);
      if (retired_) return;
      retired_ = true;
      DetachTimingReceipt();
      windows_.clear();
      gpu = std::move(gpu_retirements_);
      cv_.notify_one();
    }
    if (gpu) gpu->Stop();
  }
  void Wait() override {
    std::unique_lock lock(mutex_);
    cv_.wait(lock, [this] { return done_; });
  }
 private:
  // Read under |mutex_| at delivery, not just when a work item is queued.
  bool Current(Owner owner, uint64_t generation) const {
    return !retired_ && !revoked_ && owner == owner_ && generation == generation_;
  }
  void ArmCpuObservation(uint64_t epoch) {
    if (epoch > cpu_observation_.epoch) cpu_observation_ = {epoch, false};
  }
  void HandleCpuRearm(Owner owner, const std::string& payload) {
    std::vector<std::string> fields;
    uint64_t generation = 0, epoch = 0;
    if (!UnpackFields(payload, 2, &fields) || !ParseUnsigned(fields[0], &generation) || !generation ||
        !ParseUnsigned(fields[1], &epoch) || !epoch) {
      Unavailable();
      return;
    }
    std::lock_guard lock(mutex_);
    if (Current(owner, generation)) ArmCpuObservation(epoch);
  }
  void HandleConfigured(Owner owner, const std::string& payload) {
    std::vector<std::string> fields;
    uint64_t generation = 0, cpu_epoch = 0;
    int width = 0, height = 0;
    double scale = 0;
    const bool observe_cpu = UnpackFields(payload, 6, &fields) && fields[4] == kObserveCpuOperation &&
        ParseUnsigned(fields[5], &cpu_epoch) && cpu_epoch;
    if ((!observe_cpu && !UnpackFields(payload, 4, &fields)) ||
        !ParseUnsigned(fields[0], &generation) || !generation ||
        !base::StringToInt(fields[1], &width) || width <= 0 ||
        !base::StringToInt(fields[2], &height) || height <= 0 ||
        !base::StringToDouble(fields[3], &scale) || !std::isfinite(scale) || scale <= 0) {
      Unavailable();
      return;
    }
    {
      std::lock_guard lock(mutex_);
      if (retired_ || revoked_ || owner != owner_ || generation < generation_) return;
      if (generation == generation_) {
        if (observe_cpu) ArmCpuObservation(cpu_epoch);
        return;
      }
      generation_ = generation;
      cpu_observation_ = {cpu_epoch, false};
      DetachTimingReceipt();
    }
    referee_->Advance(owner, generation, true);
    {
      std::lock_guard lock(mutex_);
      if (retired_) return;
      tasks_.push_back([this, generation, width, height, scale] {
        handler_->OnConfigured(generation, width, height, scale);
      });
      cv_.notify_one();
    }
  }
  struct TimingCall {
    Owner owner;
    uint64_t generation, epoch;
    bool clear;
    std::string payload;
    uint64_t id;
    ViewReferee::Ticket ticket;
  };
  // An epoch clear is terminal. An out-of-order observation must not evict
  // it before the provider has a chance to enforce that same rule.
  bool CanQueueTiming(const std::optional<TimingCall>& previous, uint64_t generation,
                      const PresentationTiming& sample) const {
    return !previous || previous->owner != owner_ || previous->generation != generation ||
        sample.epoch > previous->epoch ||
        (sample.epoch == previous->epoch && (!previous->clear || sample.clear()));
  }
  struct TimingReceipt {
    Owner owner;
    uint64_t generation, epoch;
    bool phased;
    uint64_t begin, interval, budget;
  };
  void DetachTimingReceipt() {
    timing_receipt_.reset();
  }
  void QueueTimingReceipt(std::shared_ptr<TimingReceipt> receipt, ViewReferee::Outcome outcome) {
    std::lock_guard lock(mutex_);
    if (outcome != ViewReferee::Outcome::kDelivered) {
      if (timing_receipt_ == receipt) DetachTimingReceipt();
      return;
    }
    tasks_.push_back([this, receipt] { DeliverTimingReceipt(receipt); });
    tasks_.back().terminal = true;
    cv_.notify_one();
  }
  void DeliverTimingReceipt(const std::shared_ptr<TimingReceipt>& slot) {
    TimingReceipt receipt;
    {
      std::lock_guard lock(mutex_);
      receipt = *slot;
      if (timing_receipt_ == slot) DetachTimingReceipt();
    }
    handler_->OnPresentationTiming(receipt.epoch, receipt.phased, receipt.begin,
                                   receipt.interval, receipt.budget);
  }
  bool SendTiming(TimingCall call) {
    {
      std::lock_guard lock(mutex_);
      if (!active_timing_ || active_timing_->id != call.id ||
          !TimingCallIsLive(call)) return false;
    }
    std::weak_ptr<State> weak = shared_from_this();
    const bool queued = endpoint_.owned_call(Feature::kStream, call.owner, "presentation-timing", std::move(call.payload),
        [weak, ticket = call.ticket](ProviderResult result, uint64_t, std::string) {
          if (auto self = weak.lock()) self->ResolveTiming(ticket, result);
        });
    if (!queued) ResolveTiming(call.ticket, ProviderResult::kFailed);
    return queued;
  }
  void ResolveTiming(ViewReferee::Ticket ticket, ProviderResult result) {
    const bool failed = result != ProviderResult::kOk && result != ProviderResult::kCancelled &&
        result != ProviderResult::kRetired;
    if (referee_->Resolve(ticket, failed ? ViewReferee::Outcome::kFailed :
        result == ProviderResult::kOk ? ViewReferee::Outcome::kDelivered : ViewReferee::Outcome::kRetired) &&
        failed) Unavailable();
  }
  bool TimingCallIsLive(const TimingCall& call) const {
    return Current(call.owner, call.generation) && referee_->Pending(call.ticket);
  }
  void TimingComplete(uint64_t id) {
    std::optional<TimingCall> next;
    ViewReferee::Ticket retired = 0;
    {
      std::lock_guard lock(mutex_);
      if (pending_timing_ && pending_timing_->id == id) pending_timing_.reset();
      if (!active_timing_ || active_timing_->id != id) return;
      active_timing_.reset();
      next = std::exchange(pending_timing_, std::nullopt);
      // The replacement has its own authority. An old call's retirement
      // cannot revoke a live call admitted for the new geometry.
      if (next && TimingCallIsLive(*next)) {
        active_timing_ = next;
      } else if (next) {
        retired = next->ticket;
        next.reset();
      }
    }
    if (retired) referee_->Resolve(retired, ViewReferee::Outcome::kRetired);
    if (next) SendTiming(std::move(*next));
  }
  struct Window { Owner owner; bool announced; };
  bool DecideWindow(uint64_t id, bool allow, int width, int height, double scale,
                     CefRefPtr<AlloyGuestViewHandler> handler) {
    std::lock_guard lock(mutex_);
    auto found = windows_.find(id);
    if (retired_ || found == windows_.end() || found->second.owner != owner_) return false;
    if (allow && !adopt_(id, std::move(handler))) return false;
    std::string payload;
    if (!PackFields({std::to_string(id), allow ? "1" : "0", std::to_string(width),
                     std::to_string(height), base::NumberToString(scale)}, &payload)) return false;
    const Owner original = found->second.owner;
    std::weak_ptr<State> weak = shared_from_this();
    bool queued = endpoint_.owned_call(Feature::kStream, original, "window-decision", std::move(payload),
        [weak](ProviderResult result, uint64_t, std::string) {
      if (result == ProviderResult::kFailed || result == ProviderResult::kUnavailable)
        if (auto self = weak.lock()) self->Unavailable();
    });
    if (queued) windows_.erase(found);
    return queued;
  }
  void QueueWindowRetired(uint64_t id, std::string reason) {
    tasks_.push_back([this, id, reason = std::move(reason)] { handler_->OnWindowRetired(id, reason); });
    cv_.notify_one();
  }
  struct FrameDelivery {
    FrameInfo info;
    ViewReferee::Ticket ticket = 0;
    uint64_t cpu_epoch = 0;
    bool joined = false;
    CefRefPtr<AlloyGuestFrame> frame;
  };
  struct Pending {
    FrameInfo info;
    std::string description;
    bool announced = false;
    std::vector<base::ScopedFD> handles;
    std::shared_ptr<FrameDelivery> delivery;
  };
  bool StaleFrame(const FrameInfo& info) const {
    return Older(info.owner, owner_) || (info.owner == owner_ && info.generation < generation_);
  }
  void FinishFrame(const std::shared_ptr<FrameDelivery>& delivery, ViewReferee::Outcome outcome) {
    bool release = false;
    {
      std::lock_guard lock(mutex_);
      pending_.erase(delivery->info.token);
      if (outcome == ViewReferee::Outcome::kDelivered && delivery->frame) {
        tasks_.push_back([this, info = delivery->info, cpu_epoch = delivery->cpu_epoch,
                          frame = std::move(delivery->frame)] {
          DeliverFrame(info, cpu_epoch, frame);
        });
        tasks_.back().terminal = true;
        cv_.notify_one();
      } else {
        // Once import starts, its independent reference/fence path owns safe
        // storage release. An epoch ending cannot return that credit early.
        release = !delivery->joined;
      }
    }
    if (release) Released(delivery->info, true);
  }
  void DeliverFrame(const FrameInfo& info, uint64_t cpu_epoch, CefRefPtr<AlloyGuestFrame> frame) {
    handler_->OnFrame(frame);
    if (!cpu_epoch) return;
    {
      std::lock_guard lock(mutex_);
      // A callback can re-arm even the same geometry. A frame admitted before
      // that boundary must neither acknowledge nor consume the new epoch.
      if (!Current(info.owner, info.generation) || cpu_observation_.epoch != cpu_epoch ||
          cpu_observation_.acknowledged) return;
      cpu_observation_.acknowledged = true;
    }
    std::string payload;
    PackFields({std::to_string(info.generation), std::to_string(cpu_epoch), std::to_string(info.token)}, &payload);
    Call("picture-observed", std::move(payload));
  }
  void QueueInteraction(Owner owner, InteractionData input) {
    auto receipt = MakeInteraction(owner, std::move(input));
    tasks_.push_back([this, receipt] { handler_->OnInteraction(receipt); });
    tasks_.back().terminal = true;
    cv_.notify_one();
  }
  void Unavailable() {
    std::lock_guard lock(mutex_);
    if (retired_) return;
    tasks_.push_back([this] { handler_->OnUnavailable(); });
    cv_.notify_one();
  }
  void Released(FrameInfo info, bool retired = false) {
    ViewReferee::Ticket ticket = 0;
    {
      std::lock_guard lock(mutex_);
      auto found = live_.find(info.token);
      if (found == live_.end()) return;
      found->second.safe = true;
      found->second.retired |= retired || revoked_;
      ticket = found->second.ticket;
    }
    referee_->Resolve(ticket, ViewReferee::Outcome::kDelivered);
    SettleLease(info);
  }
  void FailedGpuLease(FrameInfo info) {
    ViewReferee::Ticket ticket = 0;
    {
      std::lock_guard lock(mutex_);
      const auto found = live_.find(info.token);
      if (found == live_.end()) return;
      found->second.safe = found->second.failed = true;
      ticket = found->second.ticket;
    }
    referee_->Resolve(ticket, ViewReferee::Outcome::kFailed);
    SettleLease(info);
  }
  void LeaseEnded(FrameInfo info, ViewReferee::Outcome outcome) {
    {
      std::lock_guard lock(mutex_);
      const auto found = live_.find(info.token);
      if (found == live_.end()) return;
      found->second.ended = true;
      found->second.retired |= outcome == ViewReferee::Outcome::kRetired ||
          outcome == ViewReferee::Outcome::kCancelled;
    }
    SettleLease(info);
  }
  void SettleLease(FrameInfo info) {
    bool retired = false, failed = false;
    {
      std::lock_guard lock(mutex_);
      const auto found = live_.find(info.token);
      if (found == live_.end() || !found->second.safe || !found->second.ended) return;
      retired = found->second.retired;
      failed = found->second.failed;
      bytes_ -= found->second.bytes;
      live_.erase(found);
      if (retired_) return;
    }
    // Ending generation eligibility never overrides the independent storage
    // and consumer-fence lifetime. Return the original credit exactly once.
    endpoint_.release(Feature::kStream, info.owner,
        (failed ? "failed:" : retired ? "retired:" : "") + std::to_string(info.token));
    if (failed) Unavailable();
  }
  void Accept(Owner owner, const std::string& description, stream::Resource* resource) {
    FrameInfo info;
    if (!UnpackFrame(owner, description, &info)) { Unavailable(); return; }
    std::vector<base::ScopedFD> ready;
    std::shared_ptr<FrameDelivery> delivery;
    std::shared_ptr<media::GpuRetirements> retirements;
    bool stale = false;
    {
      std::lock_guard lock(mutex_);
      if (retired_ || revoked_) return;
      uint64_t& last = resource ? last_resource_ : last_announcement_;
      if (info.token <= last) return;
      last = info.token;
      auto found = pending_.find(info.token);
      if (found == pending_.end()) {
        // With no pending join, a token the other lane already saw has
        // settled. Its tardy half must not recreate credit or release twice.
        const auto other = resource ? last_announcement_ : last_resource_;
        if (info.token <= other || live_.contains(info.token) || live_.size() >= slots_ ||
            info.bytes > budget_ - bytes_) return;
        std::weak_ptr<State> weak = shared_from_this();
        auto admitted = std::make_shared<FrameDelivery>();
        admitted->info = info;
        const auto tickets = referee_->AdmitFrameJoin(owner, info.generation, info.token,
            [weak, info](ViewReferee::Outcome outcome) {
              if (auto self = weak.lock()) self->LeaseEnded(info, outcome);
            },
            [weak, admitted](ViewReferee::Outcome outcome) {
              if (auto self = weak.lock()) self->FinishFrame(admitted, outcome);
            });
        if (!tickets.first) return;
        admitted->ticket = tickets.second;
        live_.emplace(info.token, LiveLease{info.bytes, tickets.first});
        bytes_ += info.bytes;
        Pending pending;
        pending.info = info; pending.description = description;
        pending.delivery = std::move(admitted);
        found = pending_.emplace(info.token, std::move(pending)).first;
      }
      auto& pending = found->second;
      if (pending.info.owner != owner || pending.description != description) return;
      if (resource) {
        if (!pending.handles.empty()) return;
        pending.handles = std::move(resource->handles);
      } else {
        if (pending.announced) return;
        pending.announced = true;
        // Only the control announcement is ordered with the CPU re-arm; the
        // resource half may arrive on either side of that boundary.
        if (Current(info.owner, info.generation) && IsAdvancingCpuPicture(info))
          pending.delivery->cpu_epoch = cpu_observation_.epoch;
      }
      stale = StaleFrame(info);
      if (!stale && (!pending.announced || pending.handles.empty())) return;
      delivery = pending.delivery;
      delivery->joined = !stale;
      ready = std::move(pending.handles);
      pending_.erase(found);
      if (!stale && !info.gpu.planes.empty()) {
        if (!gpu_retirements_) gpu_retirements_ = std::make_shared<media::GpuRetirements>(gpu_probe_);
        retirements = gpu_retirements_;
      }
    }
    if (stale) { referee_->Resolve(delivery->ticket, ViewReferee::Outcome::kRetired); return; }
    std::weak_ptr<State> weak = shared_from_this();
    auto release = [weak, info] {
      if (auto self = weak.lock()) self->Released(info);
    };
    CefRefPtr<AlloyGuestFrame> frame;
    if (info.gpu.planes.empty()) {
      frame = ImportFrame(info, std::move(ready[0]), std::move(release), membership_);
    } else {
      frame = gpu_import_(info, std::move(ready), std::move(retirements), std::move(release),
          [weak, info] { if (auto self = weak.lock()) self->FailedGpuLease(info); }, membership_);
    }
    if (!frame) {
      referee_->Resolve(delivery->ticket, ViewReferee::Outcome::kFailed);
      Unavailable(); return;
    }
    {
      std::lock_guard lock(mutex_);
      delivery->frame = frame;
    }
    referee_->Resolve(delivery->ticket, ViewReferee::Outcome::kDelivered);
  }
  void Run() {
    ALLOY_NAME_THIS_THREAD("AlloyStream");
    for (;;) {
      std::function<void()> task;
      std::deque<CallbackTask> abandoned;
      bool skip = false;
      {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [this] { return retired_ || !tasks_.empty(); });
        if (retired_) {
          abandoned.swap(tasks_);
        } else {
          skip = revoked_ && !tasks_.front().terminal;
          task = std::move(tasks_.front()); tasks_.pop_front();
        }
      }
      if (!task) {
        // Ready frame/timing payloads and claimed interaction outcomes own
        // delivery even after ordinary callback admission has been revoked.
        for (auto& pending : abandoned) if (pending.terminal) pending();
        break;
      }
      if (!skip) task();
    }
    handler_->OnClosed();
    handler_ = nullptr;
    std::lock_guard lock(mutex_);
    done_ = true;
    cv_.notify_all();
  }
  const ExtensionEndpoint endpoint_;
  const ViewAdoption adopt_;
  const GpuFrameImport gpu_import_;
  const media::FenceProbe gpu_probe_;
  const std::shared_ptr<FrameMembership> membership_ = std::make_shared<FrameMembership>();
  std::mutex mutex_;
  std::condition_variable cv_;
  bool started_ = false, retired_ = false, done_ = false;
  uint32_t slots_ = 0;
  uint64_t budget_ = 0, bytes_ = 0, generation_ = 0;
  uint64_t last_resource_ = 0, last_announcement_ = 0;
  Owner owner_;
  // Bound before attach publishes this sink; owner notifications can lag close.
  const std::shared_ptr<ViewReferee> referee_;
  std::optional<TimingCall> active_timing_, pending_timing_;
  std::shared_ptr<TimingReceipt> timing_receipt_;
  uint64_t timing_ticket_ = 0;
  CefRefPtr<AlloyGuestStreamHandler> handler_;
  std::deque<CallbackTask> tasks_;
  bool revoked_ = false;
  std::map<uint64_t, Pending> pending_;
  struct CpuObservation {
    uint64_t epoch = 0;
    bool acknowledged = false;
  } cpu_observation_;
  struct LiveLease {
    size_t bytes;
    ViewReferee::Ticket ticket;
    bool safe = false, ended = false, retired = false, failed = false;
  };
  std::map<uint64_t, LiveLease> live_;
  std::map<uint64_t, Window> windows_;
  std::shared_ptr<media::GpuRetirements> gpu_retirements_;
};
class Client final : public AlloyGuestStream {
 public:
  Client(ExtensionEndpoint endpoint, ViewAdoption adopt, GpuFrameImport import, media::FenceProbe probe)
      : state_(std::make_shared<State>(std::move(endpoint), std::move(adopt), import, std::move(probe))) {}
  bool Start(CefRefPtr<AlloyGuestStreamHandler> handler, uint32_t slots, uint64_t budget) override {
    return state_->Start(std::move(handler), slots, budget);
  }
  bool IsInputEpochCurrent(uint64_t view, uint64_t doc, uint64_t gen) {
    return state_->IsInputEpochCurrent(view, doc, gen);
  }
  bool HasFrame(const AlloyGuestFrame* frame) const { return state_->HasFrame(frame); }
  uint64_t SendTarget(const CefString& source, uint64_t document, uint64_t generation,
      uint64_t surface, uint64_t capture, const char* kind, CefRefPtr<CefDictionaryValue> details,
      std::shared_ptr<const base::ScopedFD> revocation) {
    return state_->Send(source, document, generation, surface, capture, kind,
                        std::move(details), std::move(revocation));
  }
  bool Configure(int width, int height, double scale, int fps) override {
    if (width <= 0 || height <= 0 || !std::isfinite(scale) || scale <= 0 || fps < 1 || fps > 60)
      return false;
    std::string payload;
    if (!PackFields({std::to_string(width), std::to_string(height),
                     base::NumberToString(scale), std::to_string(fps)}, &payload)) return false;
    return state_->Call("configure", std::move(payload));
  }
  bool ReportPresentationFeedback(uint64_t document, uint64_t generation, uint64_t epoch,
      uint64_t reference, uint64_t ready, uint64_t selected, uint64_t submitted,
      uint64_t latched, uint64_t presented, uint32_t refresh_ns, uint64_t uncertainty) override {
    return state_->Timing(document, generation,
        PresentationTiming{epoch, reference, ready, selected, submitted, latched, presented, refresh_ns, uncertainty});
  }
  uint64_t SendPointer(const CefString& source, uint64_t document, uint64_t generation,
      uint64_t surface, int x, int y, const CefString& action, int button, int clicks,
      uint32_t modifiers, uint64_t capture) override {
    auto data = CefDictionaryValue::Create();
    data->SetInt("x", x); data->SetInt("y", y); data->SetString("action", action);
    data->SetInt("button", button); data->SetInt("clicks", clicks); data->SetDouble("modifiers", modifiers);
    return state_->Send(source, document, generation, surface, capture, "pointer", data);
  }
  uint64_t SendWheel(const CefString& source, uint64_t document, uint64_t generation,
      uint64_t surface, int x, int y, int dx, int dy, uint32_t modifiers, uint64_t capture) override {
    auto data = CefDictionaryValue::Create();
    data->SetInt("x", x); data->SetInt("y", y); data->SetInt("delta_x", dx);
    data->SetInt("delta_y", dy); data->SetDouble("modifiers", modifiers);
    return state_->Send(source, document, generation, surface, capture, "wheel", data);
  }
  uint64_t SendKey(const CefString& source, uint64_t document, uint64_t generation,
      const CefKeyEvent& event, uint64_t capture) override {
    auto data = CefDictionaryValue::Create();
    data->SetInt("type", event.type); data->SetInt("windows_key_code", event.windows_key_code);
    data->SetInt("native_key_code", event.native_key_code); data->SetDouble("modifiers", event.modifiers);
    data->SetInt("character", event.character); data->SetInt("unmodified_character", event.unmodified_character);
    data->SetBool("system", event.is_system_key); data->SetBool("editable", event.focus_on_editable_field);
    return state_->Send(source, document, generation, 0, capture, "key", data);
  }
  uint64_t SendTouch(const CefString& source, uint64_t document, uint64_t generation,
      uint64_t surface, const CefTouchEvent& event, uint64_t capture) override {
    auto data = CefDictionaryValue::Create();
    data->SetInt("id", event.id); data->SetInt("type", event.type); data->SetInt("pointer_type", event.pointer_type);
    data->SetDouble("x", event.x); data->SetDouble("y", event.y); data->SetDouble("radius_x", event.radius_x);
    data->SetDouble("radius_y", event.radius_y); data->SetDouble("rotation", event.rotation_angle);
    data->SetDouble("pressure", event.pressure); data->SetDouble("modifiers", event.modifiers);
    return state_->Send(source, document, generation, surface, capture, "touch", data);
  }
  uint64_t SendFocus(const CefString& source, uint64_t document, uint64_t generation,
      bool focused, uint64_t capture) override {
    auto data = CefDictionaryValue::Create(); data->SetBool("focused", focused);
    return state_->Send(source, document, generation, 0, capture, "focus", data);
  }
  uint64_t SendCaptureLost(const CefString& source, uint64_t document,
      uint64_t generation, uint64_t capture) override {
    return state_->Send(source, document, generation, 0, capture, "capture-lost", CefDictionaryValue::Create());
  }
  uint64_t SetComposition(const CefString& source, uint64_t document, uint64_t generation,
      const CefString& text, const std::vector<CefCompositionUnderline>& underlines,
      const CefRange& replacement, const CefRange& selection, uint64_t capture) override {
    if (!ValidUtf16(text)) return 0;
    auto data = CefDictionaryValue::Create(); data->SetString("text", text);
    data->SetList("replacement", RangeList(replacement)); data->SetList("selection", RangeList(selection));
    auto lines = CefListValue::Create();
    for (size_t i = 0; i < underlines.size(); ++i) {
      auto line = CefDictionaryValue::Create();
      line->SetList("range", RangeList(CefRange(underlines[i].range.from, underlines[i].range.to)));
      line->SetDouble("color", underlines[i].color); line->SetDouble("background", underlines[i].background_color);
      line->SetInt("style", underlines[i].style); line->SetBool("thick", underlines[i].thick);
      lines->SetDictionary(i, line);
    }
    data->SetList("underlines", lines);
    return state_->Send(source, document, generation, 0, capture, "ime-set", data);
  }
  uint64_t CommitText(const CefString& source, uint64_t document, uint64_t generation,
      const CefString& text, const CefRange& replacement, int relative, uint64_t capture) override {
    if (!ValidUtf16(text)) return 0;
    auto data = CefDictionaryValue::Create(); data->SetString("text", text);
    data->SetList("replacement", RangeList(replacement)); data->SetInt("relative_cursor", relative);
    return state_->Send(source, document, generation, 0, capture, "ime-commit", data);
  }
  uint64_t FinishComposition(const CefString& source, uint64_t document, uint64_t generation,
      bool keep, uint64_t capture) override {
    auto data = CefDictionaryValue::Create(); data->SetBool("keep_selection", keep);
    return state_->Send(source, document, generation, 0, capture, "ime-finish", data);
  }
  uint64_t CancelComposition(const CefString& source, uint64_t document, uint64_t generation,
      uint64_t capture) override {
    return state_->Send(source, document, generation, 0, capture, "ime-cancel", CefDictionaryValue::Create());
  }
 private:
  static CefRefPtr<CefListValue> RangeList(const CefRange& range) {
    auto result = CefListValue::Create();
    result->SetDouble(0, range.from == std::numeric_limits<uint32_t>::max() ? -1.0 : range.from);
    result->SetDouble(1, range.to == std::numeric_limits<uint32_t>::max() ? -1.0 : range.to);
    return result;
  }
  const std::shared_ptr<State> state_;
  IMPLEMENT_REFCOUNTING(Client);
};
}
CefRefPtr<AlloyGuestStream> MakeClient(ExtensionEndpoint endpoint, ViewAdoption adopt,
    GpuFrameImport import, media::FenceProbe probe) {
  return new Client(std::move(endpoint), std::move(adopt), import, std::move(probe));
}
bool IsInputEpochCurrent(CefRefPtr<AlloyGuestStream> stream, uint64_t view,
                         uint64_t document, uint64_t generation) {
  return stream && static_cast<Client*>(stream.get())->IsInputEpochCurrent(view, document, generation);
}
bool CanTargetFrame(CefRefPtr<AlloyGuestStream> stream, CefRefPtr<AlloyGuestFrame> frame) {
  return stream && frame && static_cast<Client*>(stream.get())->HasFrame(frame.get()) &&
      frame->GetDocumentId() && frame->GetGeneration() && frame->GetSurface() <= 1 &&
      IsInputEpochCurrent(stream, frame->GetViewId(), frame->GetDocumentId(), frame->GetGeneration());
}
uint64_t SendTargetInput(CefRefPtr<AlloyGuestStream> stream, const CefString& source,
    uint64_t document, uint64_t generation, uint64_t surface, uint64_t capture,
    const char* kind, CefRefPtr<CefDictionaryValue> details,
    std::shared_ptr<const base::ScopedFD> revocation) {
  return static_cast<Client*>(stream.get())->SendTarget(source, document, generation, surface,
      capture, kind, std::move(details), std::move(revocation));
}
}  // namespace alloy::guest::stream
