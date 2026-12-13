// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_MICROPHONE_BROKER_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_MICROPHONE_BROKER_H_

#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "base/functional/callback.h"
#include "base/functional/function_ref.h"
#include "base/memory/ref_counted.h"
#include "base/memory/weak_ptr.h"
#include "base/sequence_checker.h"
#include "base/time/time.h"
#include "base/types/expected.h"
#include "base/unguessable_token.h"
#include "brave/alloy/guest/capture/audio_packetizer.h"
#include "brave/alloy/guest/capture/audio_stream_start.h"
#include "brave/alloy/guest/capture/capture_outcomes.h"
#include "brave/alloy/guest/capture/capture_release.h"
#include "brave/alloy/guest/capture/capture_view_owner.h"
#include "brave/alloy/guest/capture/device_consent.h"
#include "brave/alloy/guest/capture/microphone_packet.h"
#include "brave/alloy/guest/capture/microphone_packet_delivery.h"

namespace alloy::capture {

struct MicrophoneDevice {
  // Provider-local identity, never exposed to the page.
  std::string id;
  std::string label;
  int channels = 1;
};

// Decision (e): a stream that closed without a page reason ends its document;
// only a lost AudioService pipe is a device error.
CaptureStopReason MicrophoneRecordingEndReason(MicrophoneRecordingEnd end);

// How an audio stream's recording end retires it: the page's recorded reason
// (decision d) wins; otherwise the recording end's own cause.
CaptureEndReason AudioRecordingEndReason(CaptureStopReason recorded,
                                         MicrophoneRecordingEnd end,
                                         bool live);

// One microphone request (v3 section 3, row 1). |candidates| are the app's
// device IDs the page may get, the page's choice first.
struct MicrophoneRequestInfo {
  guest::Owner owner;
  std::string origin;
  std::string embedding_origin;
  bool main_frame = false;
  bool user_gesture = false;
  std::vector<std::string> candidates;
};

// One microphone stream (v3 section 4, row 1). |channels| is the device's;
// Started must keep it (clarification 4).
struct MicrophoneStreamInfo {
  guest::Owner owner;
  std::string device;
  int channels = 1;
  uint64_t request_id = 0;
};

// The app's microphone provider, called on the binding sequence. Request,
// stream and unbind outcomes follow v3: one request end per request, one
// stream end per stream, then OnUnbound last.
class MicrophoneProvider {
 public:
  virtual ~MicrophoneProvider() = default;
  virtual void OnCaptureRequest(const MicrophoneRequestInfo& info,
                                std::shared_ptr<DeviceConsent> consent) = 0;
  virtual void OnCaptureRequestEnded(uint64_t request_id,
                                     CaptureRequestOutcome outcome,
                                     CaptureEndReason cancel_reason) = 0;
  virtual void OnAudioStreamStart(const MicrophoneStreamInfo& info,
                                  scoped_refptr<AudioStreamStart> reply) = 0;
  // Internal end accounting (2A (j), (n), (o)), not app-facing: the ingress
  // results the browser observed, and the app's loss that no packet carried.
  // It runs synchronously as the stream retires, before the posted
  // OnStreamEnded, so the guest's terminal record snapshots the app's ring
  // at that moment (2A (k)). It must not call back into the broker.
  virtual void OnAudioStreamAccounting(uint64_t stream_id,
                                       CaptureEndReason reason,
                                       MicrophoneIngressAccounting ingress,
                                       MicrophonePacketGap app_pending) {}
  virtual void OnStreamEnded(uint64_t stream_id, CaptureEndReason reason) = 0;
  virtual void OnUnbound() = 0;
};

// Browser-private utility transport. If revoked while Register is pending,
// the transport must serialize that revoke after registration on the same lane.
class MicrophoneTransport {
 public:
  struct RecordingEvents {
    base::OnceClosure started;
    base::OnceCallback<void(MicrophoneRecordingEnd)> ended;
  };

  virtual ~MicrophoneTransport() = default;
  // |capacity| bounds the stream's packets held between the app and the
  // utility, including the one in flight (v3 section 4, row 2).
  virtual void Register(base::UnguessableToken endpoint,
                        int channels,
                        size_t capacity,
                        RecordingEvents events,
                        base::OnceCallback<void(bool)> reply) = 0;
  virtual bool Push(base::UnguessableToken endpoint, MicrophonePacket packet) = 0;
  // How many packets Push takes now: the stream's capacity less the packets
  // it still holds. Zero for an endpoint that can't take packets yet.
  virtual size_t FreeSlots(base::UnguessableToken endpoint) const = 0;
  virtual MicrophoneIngressAccounting Accounting(base::UnguessableToken) const {
    return {};
  }
  virtual void Revoke(base::UnguessableToken endpoint) = 0;
  // The app's mute of a registered endpoint, pushed to the page at once
  // (clarification 3).
  virtual void SetMuted(base::UnguessableToken endpoint, bool muted) {}
};

// One per view. Only the view's native adapter may mint or retire documents.
// Document retirement must be driven by exact browser-document lifetime, not
// main-frame state or picture generations. A request asks the bound provider
// unless the document already holds a grant for the device; an allowed
// request starts one stream, and only Ready publishes its endpoint, once the
// provider started it and the utility registered it.
class MicrophoneBroker : public base::RefCounted<MicrophoneBroker> {
 public:
  using Document = CaptureViewOwner::Document;
  using Binding = base::UnguessableToken;
  using Endpoint = base::UnguessableToken;

  struct Entry {
    // Catalog identity passed to Chromium's normal device-ID translation.
    std::string id;
    std::string label;
    int channels;
  };
  // On success, also the granted device's catalog ID.
  using Ready = base::OnceCallback<
      void(base::expected<Endpoint, CaptureStartFailure>, std::string)>;

  MicrophoneBroker(std::shared_ptr<CaptureViewOwner> owner,
                   std::unique_ptr<MicrophoneTransport> transport);
  // Binding again replaces the provider: the old binding is unbound first.
  Binding Bind(std::shared_ptr<MicrophoneProvider> provider);
  // Pending requests end CANCELLED/UNBOUND, streams UNBOUND, grants are
  // dropped, then the provider gets OnUnbound.
  void Unbind(Binding binding);
  bool SetCatalog(Binding binding, std::vector<MicrophoneDevice> devices);
  std::vector<Entry> Catalog() const;

  bool HasConsent(Document document, const std::string& catalog_id) const;
  // Revokes the document's microphone grants; its streams end REVOKED.
  void RevokeGrants(Binding binding, Document document);
  // |info.candidates| are catalog IDs. The release covers the pending
  // request and then the admitted stream.
  CaptureRelease Request(Document document,
                         MicrophoneRequestInfo info,
                         Ready ready);

  // Regular views: the app's interleaved PCM for a started stream (v3
  // section 4, row 3). Until the page records, writes find no free slots.
  AudioWriteResult WriteAudio(uint64_t stream_id,
                              const float* interleaved,
                              size_t frames,
                              base::TimeTicks first_sample,
                              uint32_t frames_lost_before);
  // Guest views: one planar packet read from the app's ring; false while
  // the page isn't recording the stream.
  bool PushAudio(uint64_t stream_id, MicrophonePacket packet);
  // The app's End(): the stream ends REVOKED and the document's grant for
  // its device is revoked (v3 section 4, row 6).
  bool EndStream(uint64_t stream_id);
  // A later Fail from the app: the live stream ends DEVICE_ERROR, and the
  // grant stays.
  bool DeviceError(uint64_t stream_id);
  // The app's transport broke its contract (2A (l)): PROTOCOL_FAULT.
  bool ProtocolFault(uint64_t stream_id);
  // Clarification 3: the page's track mutes or unmutes at once; writes while
  // muted are accepted, dropped and counted. False for an ended stream.
  bool SetMuted(uint64_t stream_id, bool muted);
  void Close();

 private:
  friend class base::RefCounted<MicrophoneBroker>;
  ~MicrophoneBroker();

  struct Device {
    MicrophoneDevice provider_device;
    std::string catalog_id;
  };
  struct RequestState {
    guest::Owner owner;
    guest::ViewReferee::Ticket ticket;
    std::shared_ptr<MicrophoneProvider> provider;
    std::weak_ptr<DeviceConsent> consent;
    Ready ready;
    CaptureRequestOutcome outcome = CaptureRequestOutcome::kCancelled;
    CaptureEndReason cancel_reason = CaptureEndReason::kDocumentEnded;
  };
  enum class Stage { kPending, kRegistering, kLive };
  struct Stream {
    MicrophoneStreamInfo info;
    std::string catalog_id;
    std::shared_ptr<MicrophoneProvider> provider;
    scoped_refptr<AudioStreamStart> reply;
    Ready ready;
    guest::ViewReferee::Ticket ticket;
    Stage stage = Stage::kPending;
    bool recording = false;
    bool muted = false;
    std::unique_ptr<AudioPacketizer> packetizer;  // Once Started.
    CaptureStopReason stop_reason = CaptureStopReason::kUnspecified;
    CaptureEndReason end_reason = CaptureEndReason::kDocumentEnded;
    CaptureStartFailure failure = CaptureStartFailure::kError;
  };

  const Device* FindDevice(const std::string& catalog_id) const;
  const Device* FindProviderDevice(const std::string& id) const;
  Stream* FindLive(Endpoint endpoint);
  Endpoint FindStream(uint64_t stream_id) const;
  void PageStop(Endpoint endpoint, CaptureStopReason reason);
  void OnConsent(Endpoint endpoint, std::optional<std::string> device);
  void OnRequestEnded(Endpoint endpoint);
  void StartStream(Endpoint endpoint,
                   Document document,
                   const Device& device,
                   uint64_t request_id,
                   Ready ready);
  void OnStartAnswer(Endpoint endpoint, AudioStreamStart::Result result);
  void OnRegistered(Endpoint endpoint, bool registered);
  void OnRecordingStarted(Endpoint endpoint);
  void OnRecordingEnded(Endpoint endpoint, MicrophoneRecordingEnd end);
  void End(Endpoint endpoint,
           CaptureEndReason reason,
           CaptureStartFailure failure = CaptureStartFailure::kError);
  void OnTicketEnded(Endpoint endpoint);
  void RetireAll(CaptureEndReason reason);
  void RetireMatchingStreams(base::FunctionRef<bool(const Stream&)> matches,
                             CaptureEndReason reason);
  void RemoveGrants(const std::set<std::string>& removed);
  void RemoveDocumentGrants(Document document);
  void OnViewClosed();

  const scoped_refptr<base::SequencedTaskRunner> runner_;
  const std::shared_ptr<CaptureViewOwner> owner_;
  const std::unique_ptr<MicrophoneTransport> transport_;
  Binding binding_;
  std::shared_ptr<MicrophoneProvider> provider_;
  std::vector<Device> catalog_;
  std::map<Document, std::set<std::string>> grants_;
  std::map<Endpoint, RequestState> requests_;
  std::map<Endpoint, Stream> streams_;
  bool closed_ = false;
  SEQUENCE_CHECKER(sequence_checker_);
  base::CallbackListSubscription document_retirement_;
  base::CallbackListSubscription view_closed_;
  base::WeakPtrFactory<MicrophoneBroker> weak_factory_{this};
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_MICROPHONE_BROKER_H_
