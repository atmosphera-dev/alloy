// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_AUDIO_DEVICE_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_AUDIO_DEVICE_H_
#include "reference_pulse_wait.h"
#include "reference_timeline.h"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <cstring>
#include <vector>
#include <pulse/pulseaudio.h>
#include <pulse/error.h>
#include <pulse/thread-mainloop.h>
namespace alloy::reference {
// One app-owned playback or sink-input monitor stream. Each instance has one
// calling thread; PA callbacks only latch state and signal its mainloop.
// Monitor samples retain the selected sink's sound-card clock.
class AudioDevice {
 public:
  AudioDevice() = default;
  AudioDevice(const AudioDevice&) = delete;
  AudioDevice& operator=(const AudioDevice&) = delete;
  struct Timing {
    uint64_t app_us = 0, position_us = 0, sink_us = 0, source_us = 0, transport_us = 0;
    int64_t latency_us = 0, reported_latency_us = 0, raw_latency_us = 0;
    int64_t read_index = 0, write_index = 0, since_underrun = 0;
    uint32_t tlength = 0, prebuf = 0, minreq = 0;
    bool playing = false;
    uint64_t live_underflows = 0;
    std::optional<LiveAudioUnderflow::Event> last_live_underflow;
  };
  struct Route {
    uint32_t sink_input = PA_INVALID_INDEX, sink = PA_INVALID_INDEX, monitor_source = PA_INVALID_INDEX;
    std::string sink_name, monitor_name;
  };
  enum class Status { kReady, kTimingUnavailable, kOutputGone, kFailure };
  struct Observation {
    Status status = Status::kReady;
    std::optional<Timing> timing;
    std::optional<LiveAudioUnderflow::Event> live_underflow;
    uint64_t app_us = 0;
    const char* operation = "none";
    int error = 0, context_state = 0, stream_state = 0, suspended = 0;
    uint32_t device = PA_INVALID_INDEX;
    bool read_corrupt = false, write_corrupt = false;
  };
  std::optional<Route> route() const { return route_; }
  bool Open(const char* server, const char* sink, const std::function<uint64_t()>& clock = {}) {
    underflow_clock_ = clock;
    return Connect(server, sink, nullptr);
  }
  bool OpenMonitor(const char* server, const Route& route) {
    if (route.sink_input == PA_INVALID_INDEX || route.sink == PA_INVALID_INDEX ||
        route.monitor_source == PA_INVALID_INDEX) return false;
    return Connect(server, route.monitor_name.c_str(), &route);
  }
  void BeginShutdown() { wait_.BeginShutdown(); }
 private:
  bool Connect(const char* server, const char* sink, const Route* monitor) {
    if (!server || !*server || !sink || !*sink || loop_) return false;
    recording_ = monitor != nullptr;
    if (monitor) route_ = *monitor;
    loop_ = pa_threaded_mainloop_new();
    if (!loop_) return false;
    context_ = pa_context_new(pa_threaded_mainloop_get_api(loop_), "alloy-reference-app");
    if (!context_) return false;
    pa_context_set_state_callback(context_, ContextChanged, this);
    if (pa_context_connect(context_, server, PA_CONTEXT_NOFLAGS, nullptr) < 0) return false;
    pa_threaded_mainloop_lock(loop_);
    if (pa_threaded_mainloop_start(loop_) < 0) { pa_threaded_mainloop_unlock(loop_); return false; }
    running_ = true;
    bool ok = true;
    PulseWait<>::Progress connect_progress;
    while (pa_context_get_state(context_) != PA_CONTEXT_READY) {
      if (!PA_CONTEXT_IS_GOOD(pa_context_get_state(context_))) { ok = false; break; }
      if (!WaitForPulseProgress(connect_progress)) { ok = false; break; }
    }
    if (ok) {
      const pa_sample_spec spec{PA_SAMPLE_FLOAT32LE, 48000, 2};
      stream_ = pa_stream_new(context_, "app-only-reference", &spec, nullptr);
      ok = stream_ != nullptr;
    }
    if (ok) {
      pa_stream_set_state_callback(stream_, StreamChanged, this);
      pa_stream_set_write_callback(stream_, Writable, this);
      pa_stream_set_read_callback(stream_, Writable, this);
      pa_stream_set_latency_update_callback(stream_, StreamChanged, this);
      pa_stream_set_moved_callback(stream_, DeviceChanged, this);
      pa_stream_set_suspended_callback(stream_, DeviceChanged, this);
      const pa_buffer_attr attributes{uint32_t(-1), 7680, 7680, 3840, 3840};
      const auto flags = static_cast<pa_stream_flags_t>(PA_STREAM_INTERPOLATE_TIMING |
          PA_STREAM_ADJUST_LATENCY | PA_STREAM_AUTO_TIMING_UPDATE);
      if (recording_) {
        const auto record_flags = static_cast<pa_stream_flags_t>(flags | PA_STREAM_NOT_MONOTONIC | PA_STREAM_DONT_MOVE);
        ok = pa_stream_set_monitor_stream(stream_, route_->sink_input) >= 0 &&
            pa_stream_connect_record(stream_, sink, &attributes, record_flags) >= 0;
      } else {
        if (underflow_clock_) pa_stream_set_underflow_callback(stream_, Underflow, this);
        ok = pa_stream_connect_playback(stream_, sink, &attributes, flags, nullptr, nullptr) >= 0;
      }
    }
    PulseWait<>::Progress stream_progress;
    while (ok && pa_stream_get_state(stream_) != PA_STREAM_READY) {
      if (!Good()) { ok = false; break; }
      ok = WaitForPulseProgress(stream_progress);
    }
    if (ok && recording_) {
      success_ = false;
      ok = pa_stream_get_monitor_stream(stream_) == route_->sink_input &&
          pa_stream_get_device_index(stream_) == route_->monitor_source &&
          Wait(pa_context_get_source_info_by_index(context_, route_->monitor_source, SourceInfo, this));
    } else if (ok) {
      route_ = Route{};
      route_->sink_input = pa_stream_get_index(stream_);
      route_->sink = pa_stream_get_device_index(stream_);
      success_ = false;
      ok = Wait(pa_context_get_sink_info_by_index(context_, route_->sink, SinkInfo, this)) &&
          route_->sink_input != PA_INVALID_INDEX && route_->monitor_source != PA_INVALID_INDEX;
    }
    pa_threaded_mainloop_unlock(loop_);
    return ok;
  }
 public:
  struct Capture {
    std::vector<float> samples;
    std::optional<Timing> timing;
    int64_t first_app_us = 0;
    Observation observation;
    size_t missing_frames = 0;
  };
  // Nonblocking with respect to sample arrival. The owner can stop even when
  // the input is idle. Sample holes and unavailable timing are explicit missing
  // observations, never fabricated PCM/timestamps or playback/recorder failures.
  bool Read(const std::function<uint64_t()>& clock, Capture* capture) {
    capture->samples.clear();
    capture->first_app_us = 0;
    capture->observation = {};
    capture->missing_frames = 0;
    pa_threaded_mainloop_lock(loop_);
    capture->timing.reset();
    bool ok = recording_ && DeviceReady();
    const size_t available = ok ? pa_stream_readable_size(stream_) : size_t(-1);
    ok = ok && available != size_t(-1);
    if (ok && available) {
      const void* data = nullptr;
      size_t bytes = 0;
      ok = pa_stream_peek(stream_, &data, &bytes) >= 0 && bytes % 8 == 0;
      if (ok) {
        if (data && bytes) {
          capture->samples.resize(bytes / sizeof(float));
          memcpy(capture->samples.data(), data, bytes);
        } else {
          capture->missing_frames = bytes / 8;
          capture->observation = State(clock, "monitor-hole");
          capture->observation.status = Status::kTimingUnavailable;
        }
        if (bytes) ok = pa_stream_drop(stream_) >= 0;
      }
    }
    if (!ok) {
      capture->observation = State(clock, "monitor-read");
      if (capture->observation.status == Status::kReady) capture->observation.status = Status::kFailure;
    }
    pa_threaded_mainloop_unlock(loop_);
    if (!ok || capture->samples.empty()) return ok || capture->observation.status == Status::kTimingUnavailable;
    capture->observation = Observe(clock);
    if (capture->observation.status == Status::kTimingUnavailable) return true;
    if (!capture->observation.timing) return false;
    capture->timing = capture->observation.timing;
    // After drop, latency locates the END of this chunk. Monitor latency may
    // be negative: these samples can still be ahead of the hardware playhead.
    capture->first_app_us = static_cast<int64_t>(capture->timing->app_us) - capture->timing->reported_latency_us -
        static_cast<int64_t>(capture->samples.size() / 2 * 1000000 / 48000);
    return true;
  }
  bool Write(const void* data, size_t bytes, bool live = false, size_t* submitted = nullptr) {
    pa_threaded_mainloop_lock(loop_);
    if (submitted) *submitted = 0;
    if (!live) DisarmUnderflow();
    bool ok = DeviceReady();
    const auto* source = static_cast<const uint8_t*>(data);
    PulseWait<>::Progress progress;
    while (ok && bytes) {
      const size_t writable = pa_stream_writable_size(stream_);
      if (writable == size_t(-1)) { ok = false; break; }
      if (!writable) { ok = WaitForPulseProgress(progress) && DeviceReady(); continue; }
      const size_t count = std::min(bytes, writable);
      ok = pa_stream_write(stream_, source, count, nullptr, 0, PA_SEEK_RELATIVE) >= 0;
      if (!ok) break;
      progress.Advanced();
      underflow_.Submitted(count, live);
      if (submitted) *submitted += count;
      source += count; bytes -= count;
    }
    pa_threaded_mainloop_unlock(loop_);
    return ok;
  }
  bool Drain() {
    pa_threaded_mainloop_lock(loop_);
    DisarmUnderflow();
    success_ = false;
    const bool ok = Good() && Wait(pa_stream_drain(stream_, Completed, this), true);
    pa_threaded_mainloop_unlock(loop_); return ok;
  }
  void ResetLiveUnderflow() {
    pa_threaded_mainloop_lock(loop_);
    DisarmUnderflow();
    pa_threaded_mainloop_unlock(loop_);
  }
  // No new mainloop-lock wait in the ordinary, no-underflow packet path.
  bool HasLiveUnderflow() const { return underflow_pending_.load(); }
  void CompleteLiveUnderflow(int64_t index) {
    pa_threaded_mainloop_lock(loop_);
    if (underflow_.Complete(index)) underflow_pending_ = false;
    pa_threaded_mainloop_unlock(loop_);
  }
  uint64_t LiveUnderflowCount() {
    pa_threaded_mainloop_lock(loop_);
    const auto count = underflow_.episodes();
    pa_threaded_mainloop_unlock(loop_);
    return count;
  }
  bool StartQueued() {
    pa_threaded_mainloop_lock(loop_);
    success_ = false;
    const bool ok = Good() && Wait(pa_stream_trigger(stream_, Completed, this));
    pa_threaded_mainloop_unlock(loop_); return ok;
  }
  Observation Health(const std::function<uint64_t()>& clock, const char* operation) {
    pa_threaded_mainloop_lock(loop_);
    auto result = State(clock, operation);
    pa_threaded_mainloop_unlock(loop_);
    return result;
  }
  Observation Observe(const std::function<uint64_t()>& clock, bool recovery = false) {
    pa_threaded_mainloop_lock(loop_);
    auto result = State(clock, "timing-info");
    // Use Pulse's asynchronously refreshed, interpolated clock. An explicit
    // timing round trip here can starve the PCM writer while the server is busy.
    const auto* info = result.status == Status::kReady ? pa_stream_get_timing_info(stream_) : nullptr;
    if (info) { result.read_corrupt = info->read_index_corrupt; result.write_corrupt = info->write_index_corrupt; }
    bool ok = info && !result.read_corrupt && !result.write_corrupt;
    Timing value;
    pa_usec_t latency = 0, position = 0;
    int negative = 0;
    if (ok) { result.operation = "latency"; ok = pa_stream_get_latency(stream_, &latency, &negative) >= 0; }
    if (ok) { result.operation = "position"; ok = pa_stream_get_time(stream_, &position) >= 0; }
    if (ok) {
      value.app_us = clock(); value.position_us = position;
      value.reported_latency_us = negative ? -static_cast<int64_t>(latency) : static_cast<int64_t>(latency);
      // PA's playback latency API itself clamps an underrun to zero. Preserve
      // its signed write-position minus device-position relationship too.
      value.latency_us = recording_ ? value.reported_latency_us :
          static_cast<int64_t>(static_cast<__int128>(info->write_index) * 1000000 / (48000 * 8) - position);
      value.raw_latency_us = static_cast<int64_t>(static_cast<__int128>(info->write_index - info->read_index) * 1000000 / (48000 * 8)) +
          (recording_ ? static_cast<int64_t>(info->source_usec) + static_cast<int64_t>(info->transport_usec) -
                        static_cast<int64_t>(info->sink_usec) :
                        static_cast<int64_t>(info->sink_usec) - static_cast<int64_t>(info->transport_usec));
      value.sink_us = info->sink_usec; value.source_us = info->source_usec; value.transport_us = info->transport_usec;
      value.read_index = info->read_index; value.write_index = info->write_index;
      value.since_underrun = info->since_underrun; value.playing = info->playing;
      value.live_underflows = underflow_.episodes();
      value.last_live_underflow = underflow_.last();
      const auto* attributes = pa_stream_get_buffer_attr(stream_);
      if (attributes) { value.tlength = attributes->tlength; value.prebuf = attributes->prebuf; value.minreq = attributes->minreq; }
    }
    if (ok) {
      result.timing = value; result.app_us = value.app_us;
      if (recovery) {
        result.live_underflow = underflow_.ConfirmStopped(value.playing, value.read_index);
        underflow_pending_ = underflow_.pending();
      }
    }
    else {
      const auto health = State(clock, result.operation);
      result.app_us = health.app_us; result.error = health.error;
      result.context_state = health.context_state; result.stream_state = health.stream_state;
      result.device = health.device; result.suspended = health.suspended;
      result.status = health.status;
      if (result.status == Status::kReady)
        result.status = (result.read_corrupt || result.write_corrupt) ? Status::kTimingUnavailable :
            FatalError(result.error) ? Status::kFailure : Status::kTimingUnavailable;
    }
    pa_threaded_mainloop_unlock(loop_);
    return result;
  }
  ~AudioDevice() {
    if (running_) pa_threaded_mainloop_stop(loop_);
    if (stream_) pa_stream_unref(stream_);
    if (context_) { pa_context_disconnect(context_); pa_context_unref(context_); }
    if (loop_) pa_threaded_mainloop_free(loop_);
  }
 private:
  static bool FatalError(int error) {
    return error == PA_ERR_PROTOCOL || error == PA_ERR_INVALID || error == PA_ERR_INTERNAL || error == PA_ERR_IO;
  }
  bool DeviceReady() const {
    return Good() && pa_stream_get_state(stream_) == PA_STREAM_READY &&
        pa_stream_is_suspended(stream_) == 0 && (!route_ || pa_stream_get_device_index(stream_) ==
            (recording_ ? route_->monitor_source : route_->sink));
  }
  Observation State(const std::function<uint64_t()>& clock, const char* operation) const {
    Observation result;
    result.app_us = clock(); result.operation = operation;
    result.error = context_ ? pa_context_errno(context_) : PA_ERR_BADSTATE;
    result.context_state = context_ ? pa_context_get_state(context_) : PA_CONTEXT_UNCONNECTED;
    result.stream_state = stream_ ? pa_stream_get_state(stream_) : PA_STREAM_UNCONNECTED;
    if (stream_ && result.stream_state == PA_STREAM_READY) {
      result.device = pa_stream_get_device_index(stream_);
      result.suspended = pa_stream_is_suspended(stream_);
    }
    if (!DeviceReady()) result.status = FatalError(result.error) ? Status::kFailure : Status::kOutputGone;
    return result;
  }
  bool Good() const {
    return context_ && PA_CONTEXT_IS_GOOD(pa_context_get_state(context_)) &&
        stream_ && PA_STREAM_IS_GOOD(pa_stream_get_state(stream_));
  }
  bool Wait(pa_operation* operation, bool draining = false) {
    if (!operation) return false;
    PulseWait<>::Progress progress;
    while (pa_operation_get_state(operation) == PA_OPERATION_RUNNING && DeviceReady()) {
      if (draining) {
        // Only consumption of submitted PCM extends a shutdown drain. Timing
        // callbacks alone (including advancement past underrun) do not.
        const auto* info = pa_stream_get_timing_info(stream_);
        if (info && !info->read_index_corrupt && !info->write_index_corrupt)
          progress.ObserveReadIndex(std::min(info->read_index, info->write_index));
      }
      if (!WaitForPulseProgress(progress)) break;
    }
    const bool ok = DeviceReady() && pa_operation_get_state(operation) == PA_OPERATION_DONE && success_;
    if (pa_operation_get_state(operation) == PA_OPERATION_RUNNING) pa_operation_cancel(operation);
    pa_operation_unref(operation); return ok;
  }
  static void ContextChanged(pa_context*, void* data) { Signal(data); }
  static void StreamChanged(pa_stream*, void* data) { Signal(data); }
  void DisarmUnderflow() {
    underflow_.Reset();
    underflow_pending_ = false;
  }
  static void DeviceChanged(pa_stream*, void* data) {
    auto* self = static_cast<AudioDevice*>(data);
    self->DisarmUnderflow();
    Signal(data);
  }
  static void Underflow(pa_stream* stream, void* data) {
    auto* self = static_cast<AudioDevice*>(data);
    if (self->DeviceReady() &&
        self->underflow_.Notify(pa_stream_get_underflow_index(stream), self->underflow_clock_))
      self->underflow_pending_ = true;
  }
  static void Writable(pa_stream*, size_t, void* data) { Signal(data); }
  static void Completed(pa_stream*, int success, void* data) {
    auto* self = static_cast<AudioDevice*>(data); self->success_ = success; Signal(data);
  }
  static void SinkInfo(pa_context*, const pa_sink_info* info, int end, void* data) {
    auto* self = static_cast<AudioDevice*>(data);
    if (info && !end && info->name && info->monitor_source_name) {
      self->route_->sink_name = info->name;
      self->route_->monitor_name = info->monitor_source_name;
      self->route_->monitor_source = info->monitor_source;
      self->success_ = true;
    }
    if (end < 0) self->success_ = false;
    Signal(data);
  }
  static void SourceInfo(pa_context*, const pa_source_info* info, int end, void* data) {
    auto* self = static_cast<AudioDevice*>(data);
    if (info && !end) self->success_ = info->monitor_of_sink == self->route_->sink;
    if (end < 0) self->success_ = false;
    Signal(data);
  }
  bool WaitForPulseProgress(const PulseWait<>::Progress& progress) {
    return wait_.WaitForPulseProgress(progress.time(),
        [this] { pa_threaded_mainloop_unlock(loop_); },
        [this] { pa_threaded_mainloop_lock(loop_); });
  }
  static void Signal(void* data) { static_cast<AudioDevice*>(data)->wait_.Signal(); }
  PulseWait<> wait_;
  pa_threaded_mainloop* loop_ = nullptr;
  pa_context* context_ = nullptr;
  pa_stream* stream_ = nullptr;
  bool running_ = false, success_ = false, recording_ = false;
  std::optional<Route> route_;
  LiveAudioUnderflow underflow_;
  std::atomic<bool> underflow_pending_{false};
  std::function<uint64_t()> underflow_clock_;
};
}  // namespace alloy::reference
#endif
