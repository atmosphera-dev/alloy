// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_HOST_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_HOST_H_

#include <functional>
#include <map>
#include <memory>
#include <string>

#include "base/files/scoped_file.h"
#include "brave/alloy/guest/capture/guest_device_requests.h"
#include "brave/alloy/guest/capture/guest_microphone_ring.h"
#include "brave/alloy/guest/capture/microphone_broker.h"
#include "brave/alloy/guest/media/session_clock.h"

namespace alloy::capture {

// The guest browser's microphone provider for one view. Only the native view
// binds it. It forwards requests and starts to the app, answers them from
// the app's calls, and feeds packets read from the app's sealed PCM ring to
// the view's broker. Outer extension authority is checked by the session;
// inner capture authority comes from the broker.
class GuestMicrophoneHost final : public MicrophoneProvider {
 public:
  using Event = std::function<bool(std::string, std::string)>;
  // Ends one stream by stream ID: the app's End(), a late device failure or
  // a protocol fault.
  using StreamControl = std::function<bool(uint64_t)>;
  // One packet read from the app's ring, by stream ID.
  using AudioSink = std::function<bool(uint64_t, MicrophonePacket)>;

  // The app's mute of a started stream, by stream ID.
  using MuteSink = std::function<bool(uint64_t, bool)>;

  struct Sinks {
    AudioSink audio;
    MuteSink mute;
    StreamControl stop;
    StreamControl device_error;
    StreamControl protocol_fault;
    // Each stream's terminal record, once, at its end (2A (o)).
    guest::ViewReferee::CaptureTerminalSink terminal;
  };

  // |requests| is the view's request forwarder, shared with its camera host.
  GuestMicrophoneHost(std::shared_ptr<const guest::media::SessionClock> clock,
                      Event event,
                      Sinks sinks,
                      std::shared_ptr<GuestDeviceRequests> requests);
  ~GuestMicrophoneHost() override;

  bool SetCatalog(MicrophoneBroker& broker, MicrophoneBroker::Binding binding,
                  const std::string& payload);
  // The app's Started answer for a pending start, with its sealed ring. A
  // ring that can't be mapped fails the start.
  bool MapRing(const std::string& payload, const base::ScopedFD& fd);
  bool Fail(const std::string& payload);
  // Reads the named packet from the ring and hands it on; |receipt| is the
  // credit, returned once the copy is done. An invalid watermark ends the
  // stream as a protocol fault.
  bool Samples(const std::string& payload, std::string* receipt);
  bool Stop(const std::string& payload);
  bool DeviceError(const std::string& payload);
  bool Mute(const std::string& payload);

  void OnCaptureRequest(const DeviceRequestInfo& info,
                        std::shared_ptr<DeviceConsent> consent) override;
  void OnCaptureRequestEnded(uint64_t request_id,
                             CaptureRequestOutcome outcome,
                             CaptureEndReason reason) override;
  void OnAudioStreamStart(const MicrophoneStreamInfo& info,
                          scoped_refptr<AudioStreamStart> reply) override;
  void OnAudioStreamAccounting(uint64_t stream_id,
                               CaptureEndReason reason,
                               MicrophoneIngressAccounting ingress,
                               MicrophonePacketGap app_pending) override;
  void OnStreamEnded(uint64_t stream_id, CaptureEndReason reason) override;
  void OnUnbound() override;

 private:
  struct Stream {
    MicrophoneStreamInfo info;
    scoped_refptr<AudioStreamStart> reply;
    std::unique_ptr<GuestMicrophoneReader> ring;
  };
  Stream* Find(const guest::Owner& owner);
  // A stream the app has started (its ring is mapped).
  Stream* FindLive(const std::string& payload);

  const std::shared_ptr<const guest::media::SessionClock> clock_;
  const Event event_;
  const Sinks sinks_;
  const std::shared_ptr<GuestDeviceRequests> requests_;
  std::map<uint64_t, Stream> streams_;
};

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_HOST_H_
