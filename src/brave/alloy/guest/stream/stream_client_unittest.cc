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

TEST(GuestStreamClient, LateHalfDoesNotCompleteRetiredFrameTwice) {
  StreamFixture f;
  std::vector<std::pair<Owner, std::string>> released;
  f.release = [&](Feature feature, Owner owner, std::string payload) {
    EXPECT_EQ(Feature::kStream, feature);
    released.emplace_back(owner, std::move(payload));
    return true;
  };
  CefRefPtr<Handler> handler = new Handler;
  ASSERT_TRUE(f.stream->Start(handler, 1, 16));
  f.Event("configured", {"4", "2", "2", "1"});

  FrameInfo info;
  info.owner = kOwner;
  info.generation = 4;
  info.token = info.sequence = 1;
  info.width = info.height = 2;
  info.stride = 8;
  info.bytes = 16;
  std::string description, packet;
  ASSERT_TRUE(PackFrame(info, &description));
  ASSERT_TRUE(PackExtension({Feature::kStream, info.token, "frame", description}, &packet));
  auto delivered = handler->picture.get_future();
  f.sink->Event(kOwner, "frame", description);
  f.sink->OwnerChanged({1, 3, 4, 5});
  ASSERT_EQ(1u, released.size());
  EXPECT_EQ(kOwner, released.front().first);

  Resource late;
  late.envelope = {Message::kExtensionResource, {}, 0, kOwner, std::move(packet)};
  late.handles.emplace_back(memfd_create("retired-frame-fixture", MFD_CLOEXEC));
  ASSERT_TRUE(late.handles.back().is_valid());
  f.sink->Resource(std::move(late));
  EXPECT_EQ(1u, released.size()) << "late resource recreated an already retired lease";
  EXPECT_EQ("retired:1", released.front().second);
  f.sink->Retire();
  f.sink->Wait();
  EXPECT_EQ(std::future_status::timeout, delivered.wait_for(std::chrono::seconds(0)));
}

TEST(GuestStreamClient, ImportedCpuFrameBelongsOnlyToItsDeliveringStream) {
  StreamFixture a, b;
  CefRefPtr<Handler> ha = new Handler, hb = new Handler;
  auto delivered = ha->picture.get_future();
  ASSERT_TRUE(a.stream->Start(ha, 2, 1024));
  ASSERT_TRUE(b.stream->Start(hb, 2, 1024));
  a.Event("configured", {"4", "10", "10", "1"});
  b.Event("configured", {"4", "10", "10", "1"});

  FrameInfo info;
  info.owner = kOwner;
  info.generation = 4;
  info.token = info.sequence = 1;
  info.width = info.height = 2;
  info.stride = 8;
  info.bytes = 16;
  base::ScopedFD pixels(memfd_create("stream-cpu-fixture", MFD_CLOEXEC | MFD_ALLOW_SEALING));
  ASSERT_TRUE(pixels.is_valid());
  ASSERT_EQ(0, ftruncate(pixels.get(), 16));
  ASSERT_EQ(0, fcntl(pixels.get(), F_ADD_SEALS,
      F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE | F_SEAL_SEAL));
  std::string description, packet;
  ASSERT_TRUE(PackFrame(info, &description));
  ASSERT_TRUE(PackExtension({Feature::kStream, info.token, "frame", description}, &packet));
  Resource resource;
  resource.envelope = {Message::kExtensionResource, {}, 0, kOwner, std::move(packet)};
  resource.handles.push_back(std::move(pixels));
  a.sink->Resource(std::move(resource));
  a.sink->Event(kOwner, "frame", std::move(description));
  ASSERT_EQ(std::future_status::ready, delivered.wait_for(std::chrono::seconds(3)));
  auto cpu = delivered.get();
  ASSERT_TRUE(cpu);
  ASSERT_FALSE(cpu->GetGpuBuffer());
  EXPECT_TRUE(CanTargetFrame(a.stream, cpu)) << "delivering stream rejected its CPU frame";
  EXPECT_FALSE(CanTargetFrame(b.stream, cpu)) << "foreign CPU frame was accepted";
}

TEST(GuestStreamClient, CpuGenerationRetiresIncompleteGpuJoinExactlyOnce) {
  StreamFixture f;
  int retired = 0;
  f.release = [&](Feature feature, Owner owner, std::string payload) {
    EXPECT_EQ(Feature::kStream, feature);
    EXPECT_EQ(kOwner, owner);
    if (payload == "retired:1") ++retired;
    return true;
  };
  CefRefPtr<Handler> handler = new Handler;
  auto delivered = handler->picture.get_future();
  ASSERT_TRUE(f.stream->Start(handler, 1, 16));
  f.Event("configured", {"4", "2", "2", "1"});
  FrameInfo info;
  info.owner = kOwner;
  info.generation = 4;
  info.token = info.sequence = 1;
  info.width = info.height = 2;
  info.bytes = 16;
  info.gpu = {123, media::kGpuArgb8888, 0, {{8, 0, 16}}};
  auto packet = [&] {
    std::string description, payload;
    EXPECT_TRUE(PackFrame(info, &description));
    EXPECT_TRUE(PackExtension({Feature::kStream, info.token, "frame", description}, &payload));
    f.sink->Event(kOwner, "frame", std::move(description));
    return Envelope{Message::kExtensionResource, {}, 0, kOwner, std::move(payload)};
  };
  Resource old;
  old.envelope = packet();
  old.handles.emplace_back(memfd_create("retired-gpu", MFD_CLOEXEC));
  old.handles.emplace_back(eventfd(1, EFD_CLOEXEC));
  f.Event("configured", {"6", "2", "2", "1"});
  EXPECT_EQ(1, retired);
  f.sink->Resource(std::move(old));
  EXPECT_EQ(1, retired);

  info.generation = 6;
  info.token = info.sequence = 2;
  info.stride = 8;
  info.gpu = {};
  Resource cpu;
  cpu.envelope = packet();
  cpu.handles.emplace_back(memfd_create("replacement-cpu", MFD_CLOEXEC | MFD_ALLOW_SEALING));
  ASSERT_TRUE(cpu.handles.front().is_valid());
  ASSERT_EQ(0, ftruncate(cpu.handles.front().get(), 16));
  ASSERT_EQ(0, fcntl(cpu.handles.front().get(), F_ADD_SEALS,
                    F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE | F_SEAL_SEAL));
  f.sink->Resource(std::move(cpu));
  ASSERT_EQ(std::future_status::ready, delivered.wait_for(std::chrono::seconds(3)));
  auto frame = delivered.get();
  ASSERT_TRUE(frame);
  EXPECT_FALSE(frame->GetGpuBuffer());
  EXPECT_EQ(2u, frame->GetSequence());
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
