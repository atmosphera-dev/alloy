// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <memory>
#include <string>

#include "base/memory/weak_ptr.h"
#include "base/run_loop.h"
#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "base/test/test_future.h"
#include "media/capture/video/alloy_camera_endpoint.h"
#include "media/capture/video/mock_video_frame_receiver.h"
#include "media/capture/video/video_capture_device_info.h"
#include "media/capture/video_capture_types.h"
#include "mojo/public/cpp/bindings/pending_remote.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "services/video_capture/public/cpp/mock_producer.h"
#include "services/video_capture/public/cpp/mock_video_frame_handler.h"
#include "services/video_capture/shared_memory_virtual_device_mojo_adapter.h"
#include "services/video_capture/virtual_device_enabled_device_factory.h"
#include "testing/gmock/include/gmock/gmock.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace video_capture {
namespace {

using ::testing::InSequence;
using ::testing::NiceMock;

constexpr media::VideoCaptureError kEnded =
    media::VideoCaptureError::kVideoCaptureManagerDeviceConnectionLost;

// A virtual-only factory, as Alloy's private camera service uses, with one
// shared memory virtual device started in process like VideoSourceImpl does.
class AlloyCameraEndpointEndingTest : public ::testing::Test {
 protected:
  void AddAndStart(const std::string& device_id) {
    media::VideoCaptureDeviceInfo info;
    info.descriptor.device_id = device_id;
    mojo::PendingRemote<mojom::Producer> producer;
    producer_ = std::make_unique<MockProducer>(
        producer.InitWithNewPipeAndPassReceiver());
    base::test::TestFuture<DeviceFactory::AddVirtualDeviceResult> added;
    factory_.AddSharedMemoryVirtualDevice(
        info, std::move(producer), virtual_device_.BindNewPipeAndPassReceiver(),
        added.GetCallback());
    ASSERT_EQ(added.Get(), DeviceFactory::AddVirtualDeviceResult::kSuccess);

    Device* device = nullptr;
    base::RunLoop created;
    factory_.CreateDevice(
        device_id, base::BindLambdaForTesting([&](DeviceFactory::DeviceInfo r) {
          EXPECT_EQ(r.result_code, media::VideoCaptureError::kNone);
          device = r.device;
          created.Quit();
        }));
    created.Run();
    ASSERT_TRUE(device);

    EXPECT_CALL(receiver_, OnStarted());
    device->StartInProcess(media::VideoCaptureParams(),
                           receiver_weak_factory_.GetWeakPtr());
    testing::Mock::VerifyAndClearExpectations(&receiver_);
  }

  // The app ends the stream: Alloy's camera transport drops the endpoint, so
  // both producer pipes close.
  void EndFromProducer() {
    virtual_device_.reset();
    producer_.reset();
    base::RunLoop().RunUntilIdle();
  }

  base::test::SingleThreadTaskEnvironment task_environment_;
  VirtualDeviceEnabledDeviceFactory factory_{nullptr};
  std::unique_ptr<MockProducer> producer_;
  mojo::Remote<mojom::SharedMemoryVirtualDevice> virtual_device_;
  NiceMock<media::MockVideoFrameReceiver> receiver_;
  base::WeakPtrFactory<media::VideoFrameReceiver> receiver_weak_factory_{
      &receiver_};
};

TEST_F(AlloyCameraEndpointEndingTest, AppEndedEndpointErrorsBeforeStopping) {
  AddAndStart(media::AlloyCameraEndpointId(base::UnguessableToken::Create()));
  InSequence order;
  EXPECT_CALL(receiver_, OnError(kEnded));
  EXPECT_CALL(receiver_, OnStopped());
  EndFromProducer();
}

TEST_F(AlloyCameraEndpointEndingTest, OrdinaryVirtualDeviceOnlyStops) {
  AddAndStart("virtual-chromium-ordinary");
  EXPECT_CALL(receiver_, OnError).Times(0);
  EXPECT_CALL(receiver_, OnStopped());
  EndFromProducer();
}

TEST(AlloyCameraEndpointStopWithErrorTest, MojoConsumerGetsErrorBeforeStop) {
  base::test::SingleThreadTaskEnvironment task_environment;
  mojo::Remote<mojom::Producer> producer_remote;
  MockProducer producer(producer_remote.BindNewPipeAndPassReceiver());
  SharedMemoryVirtualDeviceMojoAdapter adapter(std::move(producer_remote));
  mojo::PendingRemote<mojom::VideoFrameHandler> handler_remote;
  NiceMock<MockVideoFrameHandler> handler(
      handler_remote.InitWithNewPipeAndPassReceiver());

  base::RunLoop started;
  EXPECT_CALL(handler, OnStarted()).WillOnce([&] { started.Quit(); });
  adapter.Start(media::VideoCaptureParams(), std::move(handler_remote));
  started.Run();

  InSequence order;
  base::RunLoop stopped;
  EXPECT_CALL(handler, OnError(kEnded));
  EXPECT_CALL(handler, OnStopped()).WillOnce([&] { stopped.Quit(); });
  adapter.StopWithError(kEnded);
  stopped.Run();
}

}  // namespace
}  // namespace video_capture
