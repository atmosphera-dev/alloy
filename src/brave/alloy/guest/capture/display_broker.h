// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_DISPLAY_BROKER_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_DISPLAY_BROKER_H_

#include <map>
#include <memory>
#include <optional>
#include <string>

#include "base/callback_list.h"
#include "base/functional/callback.h"
#include "base/functional/function_ref.h"
#include "base/memory/weak_ptr.h"
#include "base/sequence_checker.h"
#include "base/synchronization/lock.h"
#include "base/thread_annotations.h"
#include "base/types/expected.h"
#include "base/unguessable_token.h"
#include "brave/alloy/guest/capture/audio_packetizer.h"
#include "brave/alloy/guest/capture/audio_stream_front.h"
#include "brave/alloy/guest/capture/audio_stream_start.h"
#include "brave/alloy/guest/capture/capture_outcomes.h"
#include "brave/alloy/guest/capture/capture_release.h"
#include "brave/alloy/guest/capture/capture_view_owner.h"
#include "brave/alloy/guest/capture/microphone_broker.h"
#include "brave/alloy/guest/capture/video_stream_start.h"

namespace alloy::capture {

enum class DisplaySurface { kMonitor, kWindow, kBrowser };

// The app's chosen source. |id| is the app's opaque source ID; neither it nor
// the label is a Chromium desktop ID.
struct DisplaySource {
  std::string id;
  std::string label;
  DisplaySurface surface = DisplaySurface::kMonitor;
  bool operator==(const DisplaySource&) const = default;
};

struct DisplaySelection {
  DisplaySource source;
  bool with_audio = false;
};

struct DisplayRequestInfo {
  guest::Owner owner;
  std::string origin;
  std::string embedding_origin;
  bool main_frame = false;
  bool user_gesture = false;
  bool audio_requested = false;
  std::optional<DisplaySurface> preferred_surface;
};

// Display video and display audio are separate streams on one source.
enum class DisplayStreamKind { kVideo, kAudio };
// The kind mask bit of a display stream.
uint32_t DisplayCaptureKind(DisplayStreamKind kind);

struct DisplayStreamInfo {
  guest::Owner owner;
  DisplaySource source;
  uint64_t request_id = 0;
  DisplayStreamKind kind = DisplayStreamKind::kVideo;
};

// Whether |selection| is a valid answer to a request: a source ID, a known
// surface, and audio only where audio may be granted.
bool IsValidDisplaySelection(const DisplaySelection& selection,
                             bool audio_allowed);

// The app's one-shot answer to one display request. Dropping an unanswered
// handle denies it. Display consent is never reused (decision 21). As
// DeviceConsent, it may be answered and cancelled from different threads.
class DisplayConsent {
 public:
  using Answer = base::OnceCallback<void(std::optional<DisplaySelection>)>;
  DisplayConsent(bool audio_allowed, Answer answer);
  ~DisplayConsent();
  bool Allow(DisplaySelection selection);
  void Deny();
  void Cancel();

 private:
  const bool audio_allowed_;
  base::Lock lock_;
  Answer answer_ GUARDED_BY(lock_);
};

class DisplayProvider {
 public:
  virtual ~DisplayProvider() = default;
  virtual void OnCaptureRequest(const DisplayRequestInfo& info,
                                std::shared_ptr<DisplayConsent> consent) = 0;
  virtual void OnCaptureRequestEnded(uint64_t request_id,
                                     CaptureRequestOutcome outcome,
                                     CaptureEndReason cancel_reason) = 0;
  virtual void OnVideoStreamStart(const DisplayStreamInfo& info,
                                  scoped_refptr<VideoStreamStart> reply) = 0;
  // Display audio of the same source, with its own consent (the selection's
  // audio flag) and the microphone's PCM path.
  virtual void OnAudioStreamStart(const DisplayStreamInfo& info,
                                  scoped_refptr<AudioStreamStart> reply) = 0;
  virtual void OnRefreshRequested(uint64_t stream_id) = 0;
  // Internal end accounting of a display audio stream (2A (j), (n), (o)),
  // as the microphone's: synchronously as the stream retires, before the
  // posted OnStreamEnded. Not app-facing; it must not call back into the
  // broker.
  virtual void OnAudioStreamAccounting(uint64_t stream_id,
                                       CaptureEndReason reason,
                                       MicrophoneIngressAccounting ingress,
                                       MicrophonePacketGap app_pending) {}
  virtual void OnStreamEnded(uint64_t stream_id, CaptureEndReason reason) = 0;
  virtual void OnUnbound() = 0;
};

// Lives on the broker sequence. A Revoke after Register invalidates even a
// registration that hasn't replied yet. No retired endpoint may be reused.
class DisplayTransport {
 public:
  using Endpoint = base::UnguessableToken;
  virtual ~DisplayTransport() = default;
  // A video stream's any-thread frame slots (gap 5), attached to its start
  // and handed back with its registration; null where the app's frames
  // don't come through this transport (the guest view's host side).
  virtual scoped_refptr<VideoStreamFront> MakeFront(
      Endpoint endpoint,
      const DisplayStreamInfo& info) = 0;
  virtual void Register(Endpoint endpoint,
                        const DisplayStreamInfo& info,
                        VideoStartSettings settings,
                        scoped_refptr<VideoStreamFront> front,
                        base::OnceCallback<void(bool)> ready) = 0;
  virtual void Revoke(Endpoint endpoint) = 0;
};

// The display half of one view's capture binding. Every request asks the
// provider; an allowed request starts a video stream, and optionally an
// audio stream, on the app's chosen source. Only the Ready callback can
// publish endpoints to Chromium, once every stream of the request is live.
// Until then the streams of one request end together, with the first
// ending's reason; afterwards each ends on its own (v3 section 4, row 10).
class DisplayBroker {
 public:
  using Endpoint = DisplayTransport::Endpoint;
  struct Granted {
    Endpoint video;
    Endpoint audio;  // Empty when audio wasn't granted.
    DisplaySource source;
  };
  using RequestReady =
      base::OnceCallback<void(base::expected<Granted, CaptureStartFailure>)>;

  DisplayBroker(std::shared_ptr<DisplayProvider> provider,
                std::unique_ptr<DisplayTransport> transport,
                std::shared_ptr<CaptureViewOwner> owner,
                std::unique_ptr<MicrophoneTransport> audio_transport);
  ~DisplayBroker();

  // The release covers the pending request and then the admitted video
  // stream, which reuses the request's endpoint.
  CaptureRelease Request(CaptureViewOwner::Document document,
                         DisplayRequestInfo info,
                         RequestReady ready);
  // The audio stream's page release; the video's is Request's release.
  CaptureRelease ReleaseFor(Endpoint endpoint);
  void PageStop(Endpoint endpoint,
                CaptureStopReason reason = CaptureStopReason::kUnspecified);
  // Planar 10 ms packets for a recording display audio stream, already
  // packetized by the app side (guest views); false otherwise.
  bool PushAudio(uint64_t stream_id, MicrophonePacket packet);
  // The app's interleaved PCM for a started display audio stream (v3
  // section 4, row 3). Until the page records, writes find no free slots.
  AudioWriteResult WriteAudio(uint64_t stream_id,
                             const float* interleaved,
                             size_t frames,
                             base::TimeTicks first_sample,
                             uint32_t frames_lost_before);
  void Retire(Endpoint endpoint, CaptureEndReason reason);
  // The app's End() (REVOKED).
  bool EndStream(uint64_t stream_id);
  // v3 section 2, row 5 for display: display consent is never reused, so
  // revoking ends the document's streams of the |kinds| mask's display kinds
  // REVOKED.
  void RevokeDocument(CaptureViewOwner::Document document, uint32_t kinds);
  // A later Fail from the app: the live stream ends as a device error.
  bool DeviceError(uint64_t stream_id);
  // Clarification 3 for a display audio stream: the page's track mutes at
  // once; writes while muted are accepted, dropped and counted.
  bool SetAudioMuted(uint64_t stream_id, bool muted);
  // The app's transport broke its contract (an invalid ring watermark, 2A
  // (l)): the stream ends PROTOCOL_FAULT.
  bool ProtocolFault(uint64_t stream_id);
  // Chromium asks for a frame (a static source); live streams only.
  void RequestRefresh(Endpoint endpoint);
  // True while |document| has an active live display video capture stream.
  bool HasActiveVideoStream(CaptureViewOwner::Document document) const;
  void Unbind(CaptureEndReason reason = CaptureEndReason::kUnbound);

 private:
  struct RequestState {
    guest::Owner owner;
    guest::ViewReferee::Ticket ticket;
    std::weak_ptr<DisplayConsent> consent;
    RequestReady ready;
    CaptureRequestOutcome outcome = CaptureRequestOutcome::kCancelled;
    CaptureEndReason cancel_reason = CaptureEndReason::kDocumentEnded;
  };
  enum class Stage { kPending, kRegistering, kLive };
  struct Stream {
    DisplayStreamInfo info;
    scoped_refptr<VideoStreamStart> reply;
    RequestReady ready;  // Video streams, until published.
    guest::ViewReferee::Ticket ticket;
    Stage stage = Stage::kPending;
    CaptureEndReason end_reason = CaptureEndReason::kDocumentEnded;
    CaptureStartFailure failure = CaptureStartFailure::kError;
    // The other stream of the same request, if any.
    Endpoint sibling;
    bool published = false;
    bool pending_device_error = false;
    // Audio streams.
    scoped_refptr<AudioStreamStart> audio_reply;
    bool recording = false;
    bool muted = false;
    uint64_t pre_recording_drops = 0;
    MicrophonePacketGap pre_recording_gap;
    // Audio streams: the app's any-thread writer (gap 5).
    scoped_refptr<AudioStreamFront> front;
    // Video streams: the transport's front for the app's frames, if any.
    scoped_refptr<VideoStreamFront> video_front;
    CaptureStopReason stop_reason = CaptureStopReason::kUnspecified;
  };

  void OnConsent(Endpoint endpoint, std::optional<DisplaySelection> selection);
  void OnRequestEnded(Endpoint endpoint);
  bool StartVideo(Endpoint endpoint,
                  CaptureViewOwner::Document document,
                  DisplayStreamInfo info,
                  RequestReady ready);
  void StartAudio(Endpoint endpoint,
                  CaptureViewOwner::Document document,
                  DisplayStreamInfo info,
                  Endpoint video);
  void OnStartAnswer(Endpoint endpoint, VideoStreamStart::Result result);
  void OnAudioStartAnswer(Endpoint endpoint, AudioStreamStart::Result result);
  void OnRecordingStarted(Endpoint endpoint);
  void OnFrontPackets(Endpoint endpoint,
                      std::vector<MicrophonePacket> packets,
                      MicrophonePacketGap gap);
  void OnSlotFreed(Endpoint endpoint);
  void OnRecordingEnded(Endpoint endpoint, MicrophoneRecordingEnd end);
  void Publish(Endpoint video);
  void OnRegistered(Endpoint endpoint, bool registered);
  void End(Endpoint endpoint,
           CaptureEndReason reason,
           CaptureStartFailure failure = CaptureStartFailure::kError);
  void OnTicketEnded(Endpoint endpoint);
  Endpoint FindStream(uint64_t stream_id) const;
  Stream* FindLive(Endpoint endpoint);
  void RetireMatchingStreams(
      base::FunctionRef<bool(const DisplayStreamInfo&)> matches,
      CaptureEndReason reason);

  const scoped_refptr<base::SequencedTaskRunner> runner_;
  std::shared_ptr<DisplayProvider> provider_;
  const std::unique_ptr<DisplayTransport> transport_;
  const std::shared_ptr<CaptureViewOwner> owner_;
  const std::unique_ptr<MicrophoneTransport> audio_transport_;
  std::map<Endpoint, RequestState> requests_;
  std::map<Endpoint, Stream> streams_;
  SEQUENCE_CHECKER(sequence_checker_);
  base::CallbackListSubscription view_closed_;
  base::WeakPtrFactory<DisplayBroker> weak_factory_{this};
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_DISPLAY_BROKER_H_
