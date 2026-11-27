// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/stream/stream_client.h"

#include <chrono>
#include <future>
#include <mutex>
#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <unistd.h>

#include "brave/alloy/guest/media/gpu_lease.h"
#include "brave/alloy/guest/media/gpu_pool.h"
#include "brave/alloy/guest/stream/lease.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::stream {
namespace {
constexpr Owner kOwner{1, 2, 3, 4};

class Handler final : public AlloyGuestStreamHandler {
 public:
  Handler() : unblock_(unblock.get_future()) {}

  void OnConfigured(uint64_t generation, int, int, double) override {
    if (generation == 5) {
      entered.set_value();
      unblock_.wait();
    }
    if (generation == 6) advanced.set_value();
  }
  void OnFrame(CefRefPtr<AlloyGuestFrame> frame) override { picture.set_value(std::move(frame)); }
  void OnPopup(bool, const CefRect&, uint64_t) override {}
  void OnWindowOpen(CefRefPtr<AlloyGuestPopup>, const CefString&, const CefString&,
                    int, bool, const CefRect&) override {}
  void OnWindowRetired(uint64_t, const CefString&) override {}
  void OnInteraction(CefRefPtr<AlloyGuestInteraction>) override {}
  void OnCursor(int, CefRefPtr<CefBinaryValue>, int, int, int, int, double, uint64_t) override {}
  void OnImeBounds(const CefRange&, const std::vector<CefRect>&, uint64_t) override {}
  void OnPresentationTiming(uint64_t epoch, bool, uint64_t, uint64_t, uint64_t) override {
    last_epoch = epoch;
    ++receipts;
  }
  void OnUnavailable() override { unavailable.set_value(); }
  void OnClosed() override {}

  std::promise<void> entered, unblock, advanced;
  std::promise<void> unavailable;
  std::promise<CefRefPtr<AlloyGuestFrame>> picture;
  uint64_t last_epoch = 0;
  unsigned receipts = 0;

 private:
  std::future<void> unblock_;
  IMPLEMENT_REFCOUNTING(Handler);
};

struct StreamFixture {
  explicit StreamFixture(GpuFrameImport import = media::ImportGpuFrame,
                         media::FenceProbe probe = media::ProbeSyncFile) {
    ExtensionEndpoint endpoint;
    endpoint.attach = [this](Feature feature, std::shared_ptr<ExtensionSink> attached) {
      EXPECT_EQ(Feature::kStream, feature);
      sink = std::move(attached);
      sink->OwnerChanged(kOwner);
      return true;
    };
    endpoint.call = [](Feature, std::string, std::string, ExtensionCompletion) { return true; };
    endpoint.release = [this](Feature feature, Owner owner, std::string payload) {
      if (release) return release(feature, owner, std::move(payload));
      return true;
    };
    stream = MakeClient(std::move(endpoint), {}, import, std::move(probe));
  }
  ~StreamFixture() { if (sink) { sink->Retire(); sink->Wait(); } }

  void Event(std::string operation, std::vector<std::string> fields) {
    std::string payload;
    ASSERT_TRUE(PackFields(fields, &payload));
    sink->Event(kOwner, std::move(operation), std::move(payload));
  }

  std::shared_ptr<ExtensionSink> sink;
  CefRefPtr<AlloyGuestStream> stream;
  decltype(ExtensionEndpoint::release) release;
};

TEST(GuestStreamClient, DoesNotDeliverReceiptQueuedBeforeGeometryChanged) {
  StreamFixture f;
  CefRefPtr<Handler> handler = new Handler;
  auto entered = handler->entered.get_future(), advanced = handler->advanced.get_future();
  ASSERT_TRUE(f.stream->Start(handler, 2, 1024));
  f.Event("configured", {"5", "10", "10", "1"});
  EXPECT_EQ(std::future_status::ready, entered.wait_for(std::chrono::seconds(3)));
  f.Event("native-frame-clock", {"5", "91", "1", "1", "2", "3"});
  f.Event("configured", {"6", "10", "10", "1"});
  f.Event("popup", {"6", "1", "0", "0", "3", "3", "DIP"});
  handler->unblock.set_value();
  ASSERT_EQ(std::future_status::ready, advanced.wait_for(std::chrono::seconds(3)));
  EXPECT_EQ(0u, handler->receipts) << "delivered stale timing epoch " << handler->last_epoch;
}

TEST(GuestStreamClient, EqualNumericOwnersDoNotAuthorizeFramesFromElsewhere) {
  StreamFixture a, b;
  CefRefPtr<Handler> ha = new Handler, hb = new Handler;
  ASSERT_TRUE(a.stream->Start(ha, 2, 1024));
  ASSERT_TRUE(b.stream->Start(hb, 2, 1024));
  a.Event("configured", {"4", "10", "10", "1"});
  b.Event("configured", {"4", "10", "10", "1"});

  FrameInfo info;
  info.owner = kOwner;
  info.generation = 4;
  info.width = info.height = 2;
  info.stride = 8;
  info.bytes = 16;
  base::ScopedFD pixels(memfd_create("stream-cpu-fixture", MFD_CLOEXEC | MFD_ALLOW_SEALING));
  ASSERT_TRUE(pixels.is_valid());
  ASSERT_EQ(0, ftruncate(pixels.get(), 16));
  ASSERT_EQ(0, fcntl(pixels.get(), F_ADD_SEALS,
      F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE | F_SEAL_SEAL));
  auto cpu = ImportFrame(info, std::move(pixels), [] {});
  ASSERT_TRUE(cpu);

  media::GpuAllocation storage;
  storage.layout = {123, media::kGpuArgb8888, 0, {{8, 0, 16}}};
  storage.planes.emplace_back(memfd_create("stream-gpu-fixture", MFD_CLOEXEC));
  storage.acquire.reset(eventfd(1, EFD_CLOEXEC));
  info.stride = 0;
  info.gpu = storage.layout;
  auto gpu = media::MakeValidatedGpuFrame(info, std::move(storage),
      std::make_shared<media::GpuRetirements>(), [] {});
  ASSERT_TRUE(gpu);
  EXPECT_FALSE(CanTargetFrame(b.stream, cpu)) << "foreign CPU frame was accepted";
  EXPECT_FALSE(CanTargetFrame(b.stream, gpu)) << "foreign GPU frame was accepted";
}

class TestCopier final : public media::GpuCopier {
 public:
  bool Copy(const media::GpuSource&, media::GpuAllocation* out) override {
    out->layout = {123, media::kGpuArgb8888, 0, {{8, 0, 16}}};
    out->planes.emplace_back(memfd_create("stream-pool-fixture", MFD_CLOEXEC));
    out->acquire.reset(eventfd(1, EFD_CLOEXEC));
    return out->planes.front().is_valid() && out->acquire.is_valid();
  }
};

TEST(GuestStreamClient, BadFenceRetiresOriginalProducerPoolAndReportsUnavailable) {
  media::GpuPool pool(std::make_unique<TestCopier>());
  ASSERT_TRUE(pool.Configure(2, 32));
  base::ScopedFD source_fd(memfd_create("stream-pool-source", MFD_CLOEXEC));
  ASSERT_TRUE(source_fd.is_valid());
  ASSERT_EQ(0, ftruncate(source_fd.get(), 16));
  media::GpuSource source;
  source.width = source.height = source.coded_width = source.coded_height = 2;
  source.format = media::kGpuArgb8888;
  source.planes = {{8, 0, 16}};
  source.handles = {source_fd.get()};
  auto sent = pool.Capture(kOwner, 4, 0, source, 1, {}, 0);
  ASSERT_TRUE(sent);

  StreamFixture f([](FrameInfo info, std::vector<base::ScopedFD> handles,
                     std::shared_ptr<media::GpuRetirements> retirements,
                     std::function<void()> release, std::function<void()> failed,
                     std::shared_ptr<FrameMembership> membership) {
    media::GpuAllocation allocation;
    allocation.layout = info.gpu;
    allocation.acquire = std::move(handles.back());
    handles.pop_back();
    allocation.planes = std::move(handles);
    return media::MakeValidatedGpuFrame(info, std::move(allocation), std::move(retirements),
        std::move(release), [](int) { return true; }, std::move(failed), std::move(membership));
  }, [](int) { return media::FenceState::kError; });
  f.release = [&](Feature feature, Owner owner, std::string payload) {
    EXPECT_EQ(Feature::kStream, feature);
    EXPECT_EQ("failed:" + std::to_string(sent->token), payload);
    if (!payload.starts_with("failed:")) return false;
    return pool.FailLease(owner, sent->token);
  };
  CefRefPtr<Handler> handler = new Handler;
  auto picture = handler->picture.get_future();
  auto unavailable = handler->unavailable.get_future();
  ASSERT_TRUE(f.stream->Start(handler, 2, 32));
  f.Event("configured", {"4", "2", "2", "1"});
  std::string description, packet;
  ASSERT_TRUE(PackFrame(*sent, &description));
  ASSERT_TRUE(PackExtension({Feature::kStream, sent->token, "frame", description}, &packet));
  Resource resources;
  resources.envelope = {Message::kExtensionResource, {}, 0, kOwner, std::move(packet)};
  for (int fd : pool.Handles(sent->token)) resources.handles.emplace_back(fcntl(fd, F_DUPFD_CLOEXEC, 0));
  f.sink->Resource(std::move(resources));
  f.sink->Event(kOwner, "frame", std::move(description));
  ASSERT_EQ(std::future_status::ready, picture.wait_for(std::chrono::seconds(3)));
  auto frame = picture.get();
  EXPECT_TRUE(CanTargetFrame(f.stream, frame));
  StreamFixture foreign;
  CefRefPtr<Handler> other = new Handler;
  ASSERT_TRUE(foreign.stream->Start(other, 2, 32));
  foreign.Event("configured", {"4", "2", "2", "1"});
  EXPECT_FALSE(CanTargetFrame(foreign.stream, frame));
  base::ScopedFD fence(eventfd(1, EFD_CLOEXEC));
  ASSERT_TRUE(frame->GetGpuBuffer()->AddReleaseFence(fence.get()));
  frame = nullptr;
  ASSERT_EQ(std::future_status::ready, unavailable.wait_for(std::chrono::seconds(3)));
  EXPECT_TRUE(pool.Handles(sent->token).empty());
  EXPECT_FALSE(pool.Capture(kOwner, 4, 0, source, 2, {}, 0));
}
}  // namespace
}  // namespace alloy::guest::stream
