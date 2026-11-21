// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Real Player: queued PCM must not be starved by a blocked evidence writer.
#include "brave/alloy/guest/media/reference_player.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
namespace {
uint64_t Now() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
}
class Packet final : public AlloyGuestAudioPacket {
 public:
  Packet(uint64_t sequence, uint64_t reference) : sequence_(sequence), reference_(reference) { samples_.fill(.25f); }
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
}
int main(int argc,char** argv) {
  if (argc!=2) return 2;
  std::atomic<bool> failed{false};
  alloy::reference::Player player;
  player.Clock(0,1,1);
  if (!player.Start(argv[1],Now,[&](std::string event,std::string) {
        if (event=="player-error" || event=="recorder-gap") failed=true;
      })) return 2;
  const auto reference=Now();
  // Within the unchanged recorder credits; all PCM is ready before a log stall.
  for (unsigned i=0;i<32;++i) player.Audio(new Packet(i+1,reference+i*10000));
  player.Finish(); // Audio-only: empty video need not encode/mux successfully.
  std::cout<<"PLAYBACK_LOG_DRAIN "<<(failed?"FAIL":"PASS")<<'\n';
  return failed?1:0;
}
