// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Actual Player, encoder and Pulse regression with public CPU frame/PCM leases.
#include "brave/alloy/guest/media/reference_player.h"
#include "include/alloy/alloy_guest_media.h"
#include "include/alloy/alloy_guest_stream.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <mutex>
#include <thread>

namespace {
uint64_t Now() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
}

class Packet final : public AlloyGuestAudioPacket {
 public:
  Packet(uint64_t sequence, uint64_t reference) : sequence_(sequence), reference_(reference) {
    // Planar float32, with distinct packet, frame and channel values. Powers of
    // two make the independent Python expectation exactly representable.
    for (size_t frame = 0; frame < 480; ++frame) {
      samples_[frame] = float(sequence) / 8 + float(frame) / 65536;
      samples_[480 + frame] = -samples_[frame];
    }
  }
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
  const uint64_t sequence_, reference_;
  std::array<float, 960> samples_;
  IMPLEMENT_REFCOUNTING(Packet);
};

class Frame final : public AlloyGuestFrame {
 public:
  Frame(uint64_t sequence, uint64_t reference) : sequence_(sequence), reference_(reference) {
    pixels_.fill(static_cast<uint8_t>(sequence * 40));
  }
  CefRefPtr<AlloyGpuBuffer> GetGpuBuffer() override { return nullptr; }
  uint64_t GetViewId() override { return 1; }
  uint64_t GetDocumentId() override { return 1; }
  uint64_t GetGeneration() override { return 1; }
  uint64_t GetSurface() override { return 0; }
  uint64_t GetSequence() override { return sequence_; }
  uint64_t GetDroppedCount() override { return 0; }
  uint64_t GetCaptureTimeUs() override { return reference_; }
  bool HasReferenceTime() override { return true; }
  uint64_t GetReferenceTimeUs() override { return reference_; }
  int64_t GetSourceTimeUs() override { return reference_; }
  bool HasAdvertsHidden() override { return false; }
  int GetWidth() override { return 64; }
  int GetHeight() override { return 64; }
  size_t GetStride() override { return 64 * 4; }
  size_t GetByteSize() override { return pixels_.size(); }
  size_t ReadPixels(void* out, size_t bytes, size_t offset) override {
    if (!out || offset >= pixels_.size()) return 0;
    bytes = std::min(bytes, pixels_.size() - offset);
    memcpy(out, pixels_.data() + offset, bytes);
    return bytes;
  }
 private:
  const uint64_t sequence_, reference_;
  std::array<uint8_t, 64 * 64 * 4> pixels_;
  IMPLEMENT_REFCOUNTING(Frame);
};
}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) return 2;
  const std::string mode = argv[2];
  std::array<uint64_t, 3> offsets{0, 10000, 20000};
  if (mode == "quantized-early") offsets[1] = 9999;
  else if (mode == "quantized-late") offsets[1] = 10020;
  else if (mode == "gap") offsets = {0, 10021, 20021};
  else if (mode == "overlap") offsets = {0, 9979, 19979};
  else if (mode != "exact") return 2;
  std::atomic<bool> overlap{false};
  std::mutex log_mutex;
  alloy::reference::Player player;
  player.Clock(0, 1, 1);
  if (!player.Start(argv[1], Now, [&](std::string event, std::string fields) {
        if (event == "player-error" &&
            fields == ",\"reason\":\"recorder-overlapping-audio-reference\"") overlap = true;
        std::lock_guard lock(log_mutex);
        std::cout << "{\"event\":\"" << event << '"' << fields << "}\n";
      })) return 2;
  const auto start = Now();
  for (size_t i = 0; i < offsets.size(); ++i) {
    alloy::reference::Picture picture;
    picture.frame = new Frame(i + 1, start + i * 10000);
    player.Picture(picture);
    player.Audio(new Packet(i + 1, start + offsets[i]));
    std::this_thread::sleep_until(std::chrono::steady_clock::time_point(
        std::chrono::microseconds(start + (i + 1) * 10000)));
  }
  const bool finished = player.Finish();
  std::cout << "{\"event\":\"fixture-finish\",\"finished\":"
            << (finished ? "true" : "false") << "}\n";
  return mode == "overlap" ? (!finished && overlap ? 0 : 1) : (finished ? 0 : 1);
}
