// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Private Pulse only. The whole-sink negative control must hear both tones.
#include "brave/alloy/guest/media/reference_audio_device.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <pulse/simple.h>
#include <thread>
namespace {
uint64_t Now() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
}
double Amplitude(const std::vector<float>& pcm, double frequency) {
  double sine = 0, cosine = 0;
  const size_t frames = pcm.size() / 2;
  for (size_t i = 0; i < frames; ++i) {
    const double phase = 2 * 3.141592653589793 * frequency * i / 48000;
    sine += pcm[i * 2] * sin(phase); cosine += pcm[i * 2] * cos(phase);
  }
  return 2 * hypot(sine, cosine) / frames;
}
}
int main(int argc, char** argv) {
  if (argc != 2 || !getenv("PULSE_SERVER")) return 2;
  using alloy::reference::AudioDevice;
  AudioDevice own, other, monitor;
  if (!own.Open(getenv("PULSE_SERVER"), "alloy_app") ||
      !other.Open(getenv("PULSE_SERVER"), "alloy_app")) return 3;
  const auto route = own.route(), competing = other.route();
  if (!route || !competing || route->sink != competing->sink ||
      route->sink_input == competing->sink_input || !monitor.OpenMonitor(getenv("PULSE_SERVER"), *route)) return 4;
  pa_sample_spec spec{PA_SAMPLE_FLOAT32LE, 48000, 2};
  pa_buffer_attr attr{uint32_t(-1), 7680, 7680, 3840, 3840};
  int error = 0;
  auto* whole = pa_simple_new(getenv("PULSE_SERVER"), "negative-control", PA_STREAM_RECORD,
      route->monitor_name.c_str(), "whole-output", &spec, nullptr, &attr, &error);
  if (!whole) return 5;
  std::atomic<bool> failed{false};
  auto play = [&](AudioDevice& output, double frequency, float gain) {
    std::array<float, 960> pcm;
    for (size_t block = 0; block < 300; ++block) {
      for (size_t i = 0; i < 480; ++i) pcm[i * 2] = pcm[i * 2 + 1] =
          gain * sin(2 * 3.141592653589793 * frequency * (block * 480 + i) / 48000);
      if (!output.Write(pcm.data(), sizeof(pcm))) { failed = true; return; }
    }
    if (!output.Drain()) failed = true;
  };
  std::thread a([&] { play(own, 997, .2f); }), b([&] { play(other, 353, .6f); });
  std::vector<float> isolated, mixed;
  std::ofstream timing(std::string(argv[1]) + "/timing.jsonl");
  int64_t min_latency = INT64_MAX, max_latency = INT64_MIN;
  uint64_t last_position = 0;
  for (size_t i = 0; i < 350 && !failed; ++i) {
    std::array<float, 960> pcm{};
    if (pa_simple_read(whole, pcm.data(), sizeof(pcm), &error)) { failed = true; break; }
    mixed.insert(mixed.end(), pcm.begin(), pcm.end());
    for (;;) {
      AudioDevice::Capture capture;
      if (!monitor.Read(Now, &capture)) { failed = true; break; }
      if (capture.samples.empty()) break;
      isolated.insert(isolated.end(), capture.samples.begin(), capture.samples.end());
      if (!capture.timing) {
        timing << "{\"timing_valid\":false,\"app_us\":" << capture.observation.app_us << "}\n";
        continue;
      }
      const auto& t = *capture.timing;
      min_latency = std::min(min_latency, t.reported_latency_us);
      max_latency = std::max(max_latency, t.reported_latency_us);
      // position_us is from Pulse's sound-card clock, not the producer timer.
      last_position = t.position_us;
      timing << "{\"first_app_us\":" << capture.first_app_us << ",\"app_us\":" << t.app_us
          << ",\"latency_us\":" << t.reported_latency_us << ",\"position_us\":" << t.position_us
          << ",\"sink_us\":" << t.sink_us << ",\"source_us\":" << t.source_us
          << ",\"transport_us\":" << t.transport_us << ",\"raw_latency_us\":" << t.raw_latency_us
          << ",\"read_index\":" << t.read_index << ",\"write_index\":" << t.write_index << "}\n";
    }
  }
  a.join(); b.join(); pa_simple_free(whole);
  if (isolated.size() < 240000 || mixed.size() < 240000 || !timing) return 6;
  const auto ours = Amplitude(isolated, 997), contamination = Amplitude(isolated, 353);
  const auto whole_ours = Amplitude(mixed, 997), whole_other = Amplitude(mixed, 353);
  const bool passed = !failed && last_position > 2000000 && ours > .1 && contamination < .001 &&
      whole_ours > .1 && whole_other > .3;
  std::ofstream(std::string(argv[1]) + "/result.json") << "{\"passed\":" << (passed ? "true" : "false")
      << ",\"own_amplitude\":" << ours << ",\"other_amplitude\":" << contamination
      << ",\"whole_own_amplitude\":" << whole_ours << ",\"whole_other_amplitude\":" << whole_other
      << ",\"frames\":" << isolated.size() / 2 << ",\"min_latency_us\":" << min_latency
      << ",\"max_latency_us\":" << max_latency << ",\"sink_input\":" << route->sink_input
      << ",\"other_sink_input\":" << competing->sink_input << ",\"sink\":" << route->sink
      << ",\"monitor_source\":" << route->monitor_source << "}\n";
  std::cout << "DIRECT_MONITOR " << (passed ? "PASS" : "FAIL") << " ours=" << ours
      << " other=" << contamination << " whole_other=" << whole_other << "\n";
  return passed ? 0 : 1;
}
