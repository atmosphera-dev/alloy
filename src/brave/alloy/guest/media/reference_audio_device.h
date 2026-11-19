// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_AUDIO_DEVICE_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_AUDIO_DEVICE_H_
#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <pulse/pulseaudio.h>
#include <pulse/thread-mainloop.h>
namespace alloy::reference {
// App-only playback owner. Same backend, attributes and timing flags as the
// previous simple API; expose its signed latency and actual stream position.
// Only the playback thread calls methods; PA callbacks signal its mainloop.
class AudioDevice {
 public:
  AudioDevice() = default;
  AudioDevice(const AudioDevice&) = delete;
  AudioDevice& operator=(const AudioDevice&) = delete;
  struct Timing {
    uint64_t app_us = 0, position_us = 0, sink_us = 0, transport_us = 0;
    int64_t latency_us = 0, reported_latency_us = 0, raw_latency_us = 0;
    int64_t read_index = 0, write_index = 0, since_underrun = 0;
    uint32_t tlength = 0, prebuf = 0, minreq = 0;
    bool playing = false;
  };
  bool Open(const char* server, const char* sink) {
    if (!server || !*server || !sink || !*sink || loop_) return false;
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
    while (pa_context_get_state(context_) != PA_CONTEXT_READY) {
      if (!PA_CONTEXT_IS_GOOD(pa_context_get_state(context_))) { ok = false; break; }
      pa_threaded_mainloop_wait(loop_);
    }
    if (ok) {
      const pa_sample_spec spec{PA_SAMPLE_FLOAT32LE, 48000, 2};
      stream_ = pa_stream_new(context_, "app-only-reference", &spec, nullptr);
      ok = stream_ != nullptr;
    }
    if (ok) {
      pa_stream_set_state_callback(stream_, StreamChanged, this);
      pa_stream_set_write_callback(stream_, Writable, this);
      pa_stream_set_latency_update_callback(stream_, StreamChanged, this);
      const pa_buffer_attr attributes{uint32_t(-1), 7680, 7680, 3840, 3840};
      const auto flags = static_cast<pa_stream_flags_t>(PA_STREAM_INTERPOLATE_TIMING |
          PA_STREAM_ADJUST_LATENCY | PA_STREAM_AUTO_TIMING_UPDATE);
      ok = pa_stream_connect_playback(stream_, sink, &attributes, flags, nullptr, nullptr) >= 0;
    }
    while (ok && pa_stream_get_state(stream_) != PA_STREAM_READY) {
      if (!Good()) { ok = false; break; }
      pa_threaded_mainloop_wait(loop_);
    }
    pa_threaded_mainloop_unlock(loop_);
    return ok;
  }
  bool Write(const void* data, size_t bytes) {
    pa_threaded_mainloop_lock(loop_);
    bool ok = Good();
    const auto* source = static_cast<const uint8_t*>(data);
    while (ok && bytes) {
      const size_t writable = pa_stream_writable_size(stream_);
      if (writable == size_t(-1)) { ok = false; break; }
      if (!writable) { pa_threaded_mainloop_wait(loop_); ok = Good(); continue; }
      const size_t count = std::min(bytes, writable);
      ok = pa_stream_write(stream_, source, count, nullptr, 0, PA_SEEK_RELATIVE) >= 0;
      source += count; bytes -= count;
    }
    pa_threaded_mainloop_unlock(loop_);
    return ok;
  }
  bool Drain() {
    pa_threaded_mainloop_lock(loop_);
    success_ = false;
    const bool ok = Good() && Wait(pa_stream_drain(stream_, Completed, this));
    pa_threaded_mainloop_unlock(loop_); return ok;
  }
  bool StartQueued() {
    pa_threaded_mainloop_lock(loop_);
    success_ = false;
    const bool ok = Good() && Wait(pa_stream_trigger(stream_, Completed, this));
    pa_threaded_mainloop_unlock(loop_); return ok;
  }
  std::optional<Timing> Observe(const std::function<uint64_t()>& clock) {
    pa_threaded_mainloop_lock(loop_);
    success_ = false;
    bool ok = Good() && Wait(pa_stream_update_timing_info(stream_, Completed, this));
    Timing value;
    pa_usec_t latency = 0, position = 0;
    int negative = 0;
    const auto* info = ok ? pa_stream_get_timing_info(stream_) : nullptr;
    ok = info && !info->read_index_corrupt && !info->write_index_corrupt &&
        pa_stream_get_latency(stream_, &latency, &negative) >= 0 &&
        pa_stream_get_time(stream_, &position) >= 0;
    if (ok) {
      value.app_us = clock(); value.position_us = position;
      value.reported_latency_us = negative ? -static_cast<int64_t>(latency) : static_cast<int64_t>(latency);
      // PA's playback latency API itself clamps an underrun to zero. Preserve
      // its signed write-position minus device-position relationship too.
      value.latency_us = static_cast<int64_t>(static_cast<__int128>(info->write_index) * 1000000 / (48000 * 8) - position);
      value.raw_latency_us = static_cast<int64_t>(static_cast<__int128>(info->write_index - info->read_index) * 1000000 / (48000 * 8)) +
          static_cast<int64_t>(info->sink_usec) - static_cast<int64_t>(info->transport_usec);
      value.sink_us = info->sink_usec; value.transport_us = info->transport_usec;
      value.read_index = info->read_index; value.write_index = info->write_index;
      value.since_underrun = info->since_underrun; value.playing = info->playing;
      const auto* attributes = pa_stream_get_buffer_attr(stream_);
      if (attributes) { value.tlength = attributes->tlength; value.prebuf = attributes->prebuf; value.minreq = attributes->minreq; }
    }
    pa_threaded_mainloop_unlock(loop_);
    return ok ? std::optional<Timing>(value) : std::nullopt;
  }
  ~AudioDevice() {
    if (running_) pa_threaded_mainloop_stop(loop_);
    if (stream_) pa_stream_unref(stream_);
    if (context_) { pa_context_disconnect(context_); pa_context_unref(context_); }
    if (loop_) pa_threaded_mainloop_free(loop_);
  }
 private:
  bool Good() const {
    return context_ && PA_CONTEXT_IS_GOOD(pa_context_get_state(context_)) &&
        stream_ && PA_STREAM_IS_GOOD(pa_stream_get_state(stream_));
  }
  bool Wait(pa_operation* operation) {
    if (!operation) return false;
    while (pa_operation_get_state(operation) == PA_OPERATION_RUNNING && Good())
      pa_threaded_mainloop_wait(loop_);
    const bool ok = Good() && pa_operation_get_state(operation) == PA_OPERATION_DONE && success_;
    if (pa_operation_get_state(operation) == PA_OPERATION_RUNNING) pa_operation_cancel(operation);
    pa_operation_unref(operation); return ok;
  }
  static void ContextChanged(pa_context*, void* data) { Signal(data); }
  static void StreamChanged(pa_stream*, void* data) { Signal(data); }
  static void Writable(pa_stream*, size_t, void* data) { Signal(data); }
  static void Completed(pa_stream*, int success, void* data) {
    auto* self = static_cast<AudioDevice*>(data); self->success_ = success; Signal(data);
  }
  static void Signal(void* data) { pa_threaded_mainloop_signal(static_cast<AudioDevice*>(data)->loop_, 0); }
  pa_threaded_mainloop* loop_ = nullptr;
  pa_context* context_ = nullptr;
  pa_stream* stream_ = nullptr;
  bool running_ = false, success_ = false;
};
}  // namespace alloy::reference
#endif
