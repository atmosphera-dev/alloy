// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_GUEST_CAMERA_HOST_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_GUEST_CAMERA_HOST_H_

#include <functional>
#include <map>
#include <memory>
#include <string>

#include "base/containers/span.h"
#include "base/files/scoped_file.h"
#include "base/functional/callback.h"
#include "brave/alloy/guest/capture/guest_device_requests.h"
#include "brave/alloy/guest/capture/camera_broker.h"
#include "brave/alloy/guest/media/session_clock.h"

namespace alloy::capture {

// A read-only view of one sealed app slot. The app keeps its own writable
// mapping for reuse; this side can't resize the slot or map it writable.
class SealedFrameMapping {
 public:
  static std::unique_ptr<SealedFrameMapping> Map(const base::ScopedFD& fd,
                                                 size_t bytes);
  ~SealedFrameMapping();
  base::span<const uint8_t> bytes() const;

 private:
  SealedFrameMapping(const void* data, size_t size);
  const void* const data_;
  const size_t size_;
};

// The guest browser's camera provider for one view. It forwards requests and
// starts to the app and feeds the app's submitted slots to the view's private
// camera endpoints. A slot's credit returns only after the copy is done.
class GuestCameraHost final : public CameraProvider {
 public:
  using Event = std::function<bool(std::string, std::string)>;
  struct DeliveredFrame {
    uint64_t stream_id;
    VideoFrameFormat format;
    base::span<const uint8_t> bytes;
    base::TimeTicks captured;
    // Runs once the bytes are no longer read, also when delivery is refused.
    base::OnceClosure release;
    // The app's frame colour space (camera and display).
    VideoColorSpace color_space = VideoColorSpace::kBt709Limited;
  };
  using FrameSink = std::function<void(DeliveredFrame)>;
  using MuteSink = std::function<bool(uint64_t, bool)>;
  // The app's End() or later Fail of a started stream, by stream ID.
  using StreamSink = std::function<bool(uint64_t)>;
  using Receipt = base::OnceCallback<void(bool, std::string)>;

  // |requests| is the view's request forwarder, shared with its microphone
  // host.
  GuestCameraHost(std::shared_ptr<const guest::media::SessionClock> clock,
                  Event event, FrameSink frames, MuteSink mute,
                  StreamSink stop, StreamSink device_error,
                  std::shared_ptr<GuestDeviceRequests> requests);
  ~GuestCameraHost() override;

  bool Started(const std::string& payload);
  bool Fail(const std::string& payload);
  bool Mute(const std::string& payload);
  // kCameraStop / kCameraDeviceError for a started stream.
  bool Stop(const std::string& payload);
  bool DeviceError(const std::string& payload);
  // |receipt| runs exactly once: with the credit when the slot is free again,
  // or with false for a malformed or unknown frame.
  void Frame(const std::string& payload, base::ScopedFD fd, Receipt receipt);

  void OnCaptureRequest(const DeviceRequestInfo& info,
                        std::shared_ptr<DeviceConsent> consent) override;
  void OnCaptureRequestEnded(uint64_t request_id, CaptureRequestOutcome outcome,
                             CaptureEndReason reason) override;
  void OnStreamStart(const CameraStreamInfo& info,
                     scoped_refptr<VideoStreamStart> reply) override;
  void OnStreamEnded(uint64_t stream_id, CaptureEndReason reason) override;
  void OnUnbound() override;

 private:
  struct Stream {
    CameraStreamInfo info;
    scoped_refptr<VideoStreamStart> reply;
    size_t capacity = 0;  // Zero until the app has started the stream.
    uint64_t last_token = 0;
    base::TimeTicks last_capture;
  };
  Stream* Find(const guest::Owner& owner);

  const std::shared_ptr<const guest::media::SessionClock> clock_;
  const Event event_;
  const FrameSink frames_;
  const MuteSink mute_;
  const StreamSink stop_;
  const StreamSink device_error_;
  const std::shared_ptr<GuestDeviceRequests> requests_;
  std::map<uint64_t, Stream> streams_;
};

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_GUEST_CAMERA_HOST_H_
