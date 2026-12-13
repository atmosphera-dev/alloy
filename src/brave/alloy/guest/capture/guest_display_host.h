// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_GUEST_DISPLAY_HOST_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_GUEST_DISPLAY_HOST_H_

#include <functional>
#include <map>
#include <memory>
#include <string>

#include "base/files/scoped_file.h"
#include "brave/alloy/guest/capture/display_broker.h"
#include "brave/alloy/guest/capture/guest_camera_host.h"
#include "brave/alloy/guest/capture/guest_microphone_ring.h"
#include "brave/alloy/guest/media/session_clock.h"

namespace alloy::capture {

// The guest browser's display provider for one view. It forwards requests,
// starts and refresh requests to the app, and feeds the app's submitted
// sealed slots, of any size and format per frame, to the view's display
// endpoints. A slot's credit returns only after the copy is done. Display
// audio uses the microphone's sealed PCM ring: the app's Started answer
// arrives with the ring, and each packet names one ring credit.
class GuestDisplayHost final : public DisplayProvider {
 public:
  using Event = GuestCameraHost::Event;
  using FrameSink = GuestCameraHost::FrameSink;
  using MuteSink = GuestCameraHost::MuteSink;
  using Receipt = GuestCameraHost::Receipt;
  // Ends one stream by stream ID: the app's End(), a late device failure or
  // a protocol fault.
  using StreamControl = std::function<bool(uint64_t)>;
  // One display audio packet read from the app's ring, by stream ID.
  using AudioSink = std::function<bool(uint64_t, MicrophonePacket)>;

  struct Sinks {
    FrameSink frames;
    MuteSink mute;
    StreamControl stop;
    StreamControl device_error;
    AudioSink audio;
    StreamControl protocol_fault;
    // Each display audio stream's terminal record, once, at its end (2A (o)).
    guest::ViewReferee::CaptureTerminalSink terminal;
  };

  GuestDisplayHost(std::shared_ptr<const guest::media::SessionClock> clock,
                   Event event,
                   Sinks sinks);
  ~GuestDisplayHost() override;

  bool Consent(const std::string& payload);
  bool Started(const std::string& payload);
  // A Fail for a pending video or audio start.
  bool Fail(const std::string& payload);
  bool Mute(const std::string& payload);
  bool Stop(const std::string& payload);
  bool DeviceError(const std::string& payload);
  // |receipt| runs exactly once: with the credit when the slot is free again,
  // or with false for a malformed or unknown frame.
  void Frame(const std::string& payload, base::ScopedFD fd, Receipt receipt);
  // The app's Started answer for a pending audio start, with its sealed
  // ring. A ring that can't be mapped fails the start.
  bool AudioRing(const std::string& payload, const base::ScopedFD& fd);
  // Reads the named packet from the ring and hands it on; |receipt| is the
  // credit, returned once the copy is done. An invalid watermark ends the
  // stream as a protocol fault.
  bool AudioPacket(const std::string& payload, std::string* receipt);

  void OnCaptureRequest(const DisplayRequestInfo& info,
                        std::shared_ptr<DisplayConsent> consent) override;
  void OnCaptureRequestEnded(uint64_t request_id,
                             CaptureRequestOutcome outcome,
                             CaptureEndReason reason) override;
  void OnVideoStreamStart(const DisplayStreamInfo& info,
                          scoped_refptr<VideoStreamStart> reply) override;
  void OnAudioStreamStart(const DisplayStreamInfo& info,
                          scoped_refptr<AudioStreamStart> reply) override;
  void OnRefreshRequested(uint64_t stream_id) override;
  void OnAudioStreamAccounting(uint64_t stream_id,
                               MicrophoneIngressAccounting ingress,
                               MicrophonePacketGap app_pending) override;
  void OnStreamEnded(uint64_t stream_id, CaptureEndReason reason) override;
  void OnUnbound() override;

 private:
  struct Request {
    guest::Owner owner;
    std::shared_ptr<DisplayConsent> consent;
  };
  struct Stream {
    DisplayStreamInfo info;
    scoped_refptr<VideoStreamStart> reply;
    size_t capacity = 0;  // Zero until the app has started the stream.
    uint64_t last_token = 0;
    base::TimeTicks last_capture;
    // Audio streams.
    scoped_refptr<AudioStreamStart> audio_reply;
    std::unique_ptr<GuestMicrophoneReader> ring;
    MicrophoneIngressAccounting ingress;
  };
  void SendTerminal(Stream& stream, CaptureEndReason reason);
  Stream* Find(const guest::Owner& owner);
  Stream* FindLive(const std::string& payload);

  const std::shared_ptr<const guest::media::SessionClock> clock_;
  const Event event_;
  const Sinks sinks_;
  std::map<uint64_t, Request> requests_;
  std::map<uint64_t, Stream> streams_;
};

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_GUEST_DISPLAY_HOST_H_
