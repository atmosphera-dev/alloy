// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Real reference Player regression. Compile with its normal SDK sources; the
// driver supplies a private Pulse sink. No engine, display or native GPU needed.
#include "brave/alloy/guest/media/reference_player.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <thread>

namespace {
uint64_t Now() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
}
class Packet final : public AlloyGuestAudioPacket {
 public:
  Packet(uint64_t sequence, uint64_t reference, std::atomic<unsigned>& released)
      : sequence_(sequence), reference_(reference), released_(released) { samples_.fill(.01f); }
  uint64_t GetViewId() override { return 1; }
  uint64_t GetDocumentId() override { return 1; }
  uint64_t GetGeneration() override { return 1; }
  uint64_t GetSequence() override { return sequence_; }
  uint64_t GetFirstSample() override { return (sequence_ - 1) * 480; }
  uint64_t GetDroppedFrames() override { return 0; }
  uint64_t GetReferenceTimeUs() override { return reference_; }
  int64_t GetSourceTimeUs() override { return reference_; }
  uint64_t GetGapTimeUs() override { return 0; }
  int GetSampleRate() override { return 48000; }
  int GetChannels() override { return 2; }
  int GetChannelLayout() override { return 3; }
  int GetFrames() override { return 480; }
  size_t GetByteSize() override { return sizeof(samples_); }
  size_t ReadSamples(void* out, size_t bytes, size_t offset) override {
    if (!out || offset >= sizeof(samples_)) return 0;
    bytes = std::min(bytes, sizeof(samples_) - offset);
    memcpy(out, reinterpret_cast<const char*>(samples_.data()) + offset, bytes);
    return bytes;
  }
 private:
  ~Packet() override { ++released_; }
  const uint64_t sequence_, reference_;
  std::atomic<unsigned>& released_;
  std::array<float, 960> samples_;
  IMPLEMENT_REFCOUNTING(Packet);
};
}

int main(int argc, char** argv) {
  if (argc != 3) return 2;
  const std::string mode = argv[2];
  if (mode != "before-start" && mode != "during-start" && mode != "after-start" &&
      mode != "without-clock") return 2;
  std::atomic<unsigned> released{0};
  alloy::reference::Player player;
  if (mode == "before-start") player.Clock(0, 1, 1);
  bool saw_monitor = false;
  auto report = [&](std::string event, std::string) {
    // A sample arriving while native device setup is still in progress must
    // transfer atomically to the State when Start publishes it, too.
    if (mode == "during-start" && event == "audio-monitor") {
      player.Clock(0, 1, 1);
      saw_monitor = true;
    }
  };
  if (!player.Start(argv[1], Now, report)) return 2;
  if (mode == "during-start" && !saw_monitor) return 2;
  if (mode == "after-start") player.Clock(0, 1, 1);
  // An exchange cancelled by navigation retires only that exchange, not the
  // preceding successful mapping. Do not rescue this case with another sample.
  player.Clock(0, 0, 0);
  const auto reference = Now();
  for (unsigned i = 0; i < 64; ++i) {
    player.Audio(new Packet(i + 1, reference + i * 10000, released));
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  const auto deadline = Now() + 3000000;
  while (released.load() != 64 && Now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  if (released.load() != 64) {
    std::cerr << "CLOCK_STARTUP_STALLED mode=" << mode << " released=" << released.load() << "/64\n";
    // The external subreaper owns cleanup if a worker is stuck.
    std::quick_exit(3);
  }
  // This is deliberately audio-only: an empty video encoder need not succeed.
  // Finish must still join/drain, and the driver checks all source/playback PCM.
  player.Finish();
  std::cout << "REFERENCE_CLOCK_STARTUP_PASS " << mode << " released=64\n";
  return 0;
}
