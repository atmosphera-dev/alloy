// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Real Player: queued PCM must not be starved by a blocked evidence writer.
#include "brave/alloy/guest/media/reference_player.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstring>
#include <dlfcn.h>
#include <iostream>
#include <string_view>
#include <thread>
namespace {
uint64_t Now() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
}
class Packet final : public AlloyGuestAudioPacket {
 public:
  Packet(uint64_t sequence, uint64_t reference, float value = .25f)
      : sequence_(sequence), reference_(reference) { samples_.fill(value); }
  uint64_t GetViewId() override { return 1; }
  uint64_t GetDocumentId() override { return 1; }
  uint64_t GetGeneration() override { return 1; }
  uint64_t GetSequence() override { return sequence_; }
  uint64_t GetFirstSample() override { return (sequence_-1)*480; }
  uint64_t GetDroppedFrames() override { return 0; }
  uint64_t GetReferenceTimeUs() override { return reference_; }
  int64_t GetSourceTimeUs() override { return reference_; }
  uint64_t GetGapTimeUs() override { return 0; }
  int GetSampleRate() override { return 48000; }
  int GetChannels() override { return 2; }
  int GetChannelLayout() override { return 3; }
  int GetFrames() override { return 480; }
  size_t GetByteSize() override { return sizeof(samples_); }
  size_t ReadSamples(void* out,size_t bytes,size_t offset) override {
    if (!out || offset>=sizeof(samples_)) return 0;
    bytes=std::min(bytes,sizeof(samples_)-offset);
    memcpy(out,reinterpret_cast<const char*>(samples_.data())+offset,bytes);return bytes;
  }
 private:
  const uint64_t sequence_,reference_;
  std::array<float,960> samples_;
  IMPLEMENT_REFCOUNTING(Packet);
};

class FixturePicture final : public AlloyGuestFrame {
 public:
  FixturePicture(uint64_t reference, std::barrier<>* throttle = nullptr)
      : reference_(reference), throttle_(throttle) {}
  CefRefPtr<AlloyGpuBuffer> GetGpuBuffer() override { return nullptr; }
  uint64_t GetViewId() override { return 1; }
  uint64_t GetDocumentId() override { return 1; }
  uint64_t GetGeneration() override { return 1; }
  uint64_t GetSurface() override { return 0; }
  uint64_t GetSequence() override { return 1; }
  uint64_t GetDroppedCount() override { return 0; }
  uint64_t GetCaptureTimeUs() override { return reference_; }
  bool HasReferenceTime() override { return true; }
  uint64_t GetReferenceTimeUs() override { return reference_; }
  int64_t GetSourceTimeUs() override { return reference_; }
  bool HasAdvertsHidden() override { return false; }
  int GetWidth() override { return 256; }
  int GetHeight() override { return 16; }
  size_t GetStride() override { return 256 * 4; }
  size_t GetByteSize() override { return GetStride() * 16; }
  size_t ReadPixels(void* out, size_t bytes, size_t offset) override {
    // The virtual presenter reads the whole frame in a single call. Leave the
    // encoder's per-row reads independent, as it is with a hidden window.
    if (throttle_ && bytes == GetByteSize() && !entered_.exchange(true)) throttle_->arrive_and_wait();
    if (!out || offset >= GetByteSize()) return 0;
    bytes = std::min(bytes, GetByteSize() - offset);
    memset(out, 0xff, bytes);
    return bytes;
  }
 private:
  uint64_t reference_;
  std::barrier<>* throttle_;
  std::atomic<bool> entered_{false};
  IMPLEMENT_REFCOUNTING(FixturePicture);
};
}
void SendAfterRestart(alloy::reference::Player& player, uint64_t reference,
                      unsigned count, void (*wait_for_stall)()) {
  // Establish playback before forcing the write. No new PCM arrives during
  // the stall. Run resumed arrivals at source cadence, not as a catch-up batch.
  constexpr unsigned kStalledPacket = 12;
  for (unsigned i = 0; i < kStalledPacket; ++i) {
    std::this_thread::sleep_until(std::chrono::steady_clock::time_point(
        std::chrono::microseconds(reference + i * 10000)));
    player.Audio(new Packet(i + 1, reference + i * 10000, .125f + (i + 1) / 512.0f));
  }
  wait_for_stall();
  const uint64_t resumed = Now();
  for (unsigned i = kStalledPacket; i < count; ++i) {
    std::this_thread::sleep_until(std::chrono::steady_clock::time_point(
        std::chrono::microseconds(resumed + (i - kStalledPacket) * 10000)));
    player.Audio(new Packet(i + 1, reference + i * 10000, .125f + (i + 1) / 512.0f));
  }
  // Keep the source live while the last packet is consumed.
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
}
void SendWithJitter(alloy::reference::Player& player, uint64_t reference, void (*wait_for_seed)()) {
  auto send = [&](unsigned index) {
    player.Audio(new Packet(index + 1, reference + index * 10000, .125f + (index + 1) / 512.0f));
  };
  send(0);
  wait_for_seed();
  // Establish native headroom after the startup event, then vary delivery
  // around a steady phase without changing source timestamps or PCM.
  for (unsigned i = 1; i < 5; ++i) send(i);
  constexpr std::array<uint64_t, 4> jitter_us{15000, 12500, 17000, 14000};
  for (unsigned i = 5; i < 64; ++i) {
    std::this_thread::sleep_until(std::chrono::steady_clock::time_point(
        std::chrono::microseconds(reference + i * 10000 + jitter_us[i % jitter_us.size()])));
    send(i);
  }
}

void SendAtSourcePace(alloy::reference::Player& player, uint64_t reference,
                      unsigned packets, std::barrier<>* throttle) {
  for (unsigned i = 0; i < packets; ++i) {
    const auto at = reference + i * 10000;
    std::this_thread::sleep_until(std::chrono::steady_clock::time_point(std::chrono::microseconds(at)));
    if ((throttle && i == 10) || (!throttle && (i == 244 || i == 254 || i == 264))) {
      alloy::reference::Picture picture;
      picture.frame = new FixturePicture(at, throttle);
      player.Picture(picture);
    }
    if (throttle && i == 40) throttle->arrive_and_wait();
    player.Audio(new Packet(i + 1, at, .125f + (i + 1) / 512.0f));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(40));
}
int main(int argc,char** argv) {
  const bool restart = argc == 3 && std::string_view(argv[2]) == "--restart";
  const bool jitter = argc == 3 && std::string_view(argv[2]) == "--jitter";
  const bool long_stall = argc == 3 && std::string_view(argv[2]) == "--long-stall";
  const bool throttle = argc == 3 && std::string_view(argv[2]) == "--throttle";
  if (argc != 2 && !restart && !jitter && !long_stall && !throttle) return 2;
  const auto wait = restart || jitter ? reinterpret_cast<void (*)()>(dlsym(RTLD_DEFAULT,
      restart ? "alloy_wait_for_stalled_write" : "alloy_wait_for_jitter_seed")) : nullptr;
  if ((restart || jitter) && !wait) return 2;
  std::atomic<bool> failed{false};
  std::barrier presentation_gate(2);
  alloy::reference::Player player;
  player.Clock(0,1,1);
  if (!player.Start(argv[1],Now,[&](std::string event,std::string) {
        if (event=="player-error" || event=="recorder-gap") failed=true;
      })) return 2;
  const auto reference=Now();
  if (restart) {
    SendAfterRestart(player, reference, 64, wait);
  } else if (jitter) {
    SendWithJitter(player, reference - 30000, wait);
  } else if (long_stall || throttle) {
    SendAtSourcePace(player, reference, long_stall ? 270 : 100,
                     throttle ? &presentation_gate : nullptr);
  } else {
    // Within the unchanged recorder credits; all PCM is ready before a log stall.
    for (unsigned i=0;i<32;++i) player.Audio(new Packet(i+1,reference+i*10000));
  }
  player.Finish(); // Audio-only: empty video need not encode/mux successfully.
  std::cout<<"PLAYBACK_LOG_DRAIN "<<(failed?"FAIL":"PASS")<<'\n';
  return failed?1:0;
}
