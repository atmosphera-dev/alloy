// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Actual Player/encoder/PCM with a synthetic source, never a hardware claim.
#include "brave/alloy/guest/media/reference_player.h"
#include <algorithm>
#include <array>
#include <chrono>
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
  Packet(uint64_t sequence,uint64_t reference) : sequence_(sequence),reference_(reference) { data_.fill(.25f); }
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
  size_t GetByteSize() override { return sizeof(data_); }
  size_t ReadSamples(void* out,size_t bytes,size_t offset) override {
    if (!out || offset>=sizeof(data_)) return 0;
    bytes=std::min(bytes,sizeof(data_)-offset);memcpy(out,reinterpret_cast<const char*>(data_.data())+offset,bytes);return bytes;
  }
 private:
  uint64_t sequence_,reference_;
  std::array<float,960> data_;
  IMPLEMENT_REFCOUNTING(Packet);
};
class Frame final : public AlloyGuestFrame {
 public:
  Frame(uint64_t number,uint64_t reference) : number_(number),reference_(reference),pixels_(1920*1080*4,60) {
    const uint32_t bits=0xa5000000|number;
    for (int y=0;y<16;++y) for (int x=0;x<256;++x) {
      const auto at=(size_t(y)*1920+x)*4;
      pixels_[at]=pixels_[at+1]=pixels_[at+2]=((bits>>(x/8))&1)*255;
    }
  }
  CefRefPtr<AlloyGpuBuffer> GetGpuBuffer() override { return nullptr; }
  uint64_t GetViewId() override { return 1; }
  uint64_t GetDocumentId() override { return 1; }
  uint64_t GetGeneration() override { return 1; }
  uint64_t GetSurface() override { return 0; }
  uint64_t GetSequence() override { return number_+1; }
  uint64_t GetDroppedCount() override { return 0; }
  uint64_t GetCaptureTimeUs() override { return reference_; }
  bool HasReferenceTime() override { return true; }
  uint64_t GetReferenceTimeUs() override { return reference_; }
  int64_t GetSourceTimeUs() override { return reference_; }
  bool HasAdvertsHidden() override { return false; }
  int GetWidth() override { return 1920; }
  int GetHeight() override { return 1080; }
  size_t GetStride() override { return 1920*4; }
  size_t GetByteSize() override { return pixels_.size(); }
  size_t ReadPixels(void* out,size_t bytes,size_t offset) override {
    if (!out || offset>=pixels_.size()) return 0;
    bytes=std::min(bytes,pixels_.size()-offset);memcpy(out,pixels_.data()+offset,bytes);return bytes;
  }
 private:
  uint64_t number_,reference_;
  std::vector<uint8_t> pixels_;
  IMPLEMENT_REFCOUNTING(Frame);
};
}
int main(int argc,char** argv) {
  if (argc!=2) return 2;
  alloy::reference::Player player;
  player.Clock(0,1,1);
  if (!player.Start(argv[1],Now,[](std::string event,std::string fields) {
        std::cout<<"FIXTURE_EVENT "<<event<<fields<<std::endl;
      },true)) return 2;
  const auto start=Now(),base=start+20000;
  std::cout<<"FIXTURE_RUNNING "<<start<<std::endl;
  for (unsigned i=0;i<1200;++i) {
    if (!(i%5)) {
      alloy::reference::Picture picture;
      picture.frame=new Frame(i/5,base+i*10000);
      player.Picture(picture);
    }
    player.Audio(new Packet(i+1,base+i*10000));
    std::this_thread::sleep_until(std::chrono::steady_clock::time_point(std::chrono::microseconds(start+(i+1)*10000)));
  }
  const bool finished=player.Finish();
  std::cout<<"FIXTURE_FINISHED "<<finished<<std::endl;
  return finished?0:1;
}
