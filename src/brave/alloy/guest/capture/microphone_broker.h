// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_MICROPHONE_BROKER_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_MICROPHONE_BROKER_H_

#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "base/containers/span.h"
#include "base/functional/callback.h"
#include "base/functional/function_ref.h"
#include "base/memory/ref_counted.h"
#include "base/memory/weak_ptr.h"
#include "base/sequence_checker.h"
#include "base/time/time.h"
#include "base/types/expected.h"
#include "base/unguessable_token.h"
#include "brave/alloy/guest/capture/audio_packetizer.h"
#include "brave/alloy/guest/capture/audio_stream_front.h"
#include "brave/alloy/guest/capture/audio_stream_start.h"
#include "brave/alloy/guest/capture/capture_outcomes.h"
#include "brave/alloy/guest/capture/capture_release.h"
#include "brave/alloy/guest/capture/capture_view_owner.h"
#include "brave/alloy/guest/capture/device_consent.h"
#include "brave/alloy/guest/capture/microphone_packet.h"
#include "brave/alloy/guest/capture/microphone_packet_delivery.h"
#include "brave/alloy/guest/capture/playout_reference.h"

namespace alloy::capture {

struct MicrophoneDevice {
  // Provider-local identity, never exposed to the page.
  std::string id;
  std::string label;
  int channels = 1;
  bool operator==(const MicrophoneDevice&) const = default;
};

// v3 section 2, rows 3-4: unique, non-empty IDs; 1 or 2 channels at 48 kHz.
bool IsValidMicrophoneCatalog(base::span<const MicrophoneDevice> devices);

// Decision (e): a stream that closed without a page reason ends its document;
// only a lost AudioService pipe is a device error.
CaptureStopReason MicrophoneRecordingEndReason(MicrophoneRecordingEnd end);

// How an audio stream's recording end retires it: the page's recorded reason
// (decision d) wins; otherwise the recording end's own cause.
CaptureEndReason AudioRecordingEndReason(CaptureStopReason recorded,
                                         MicrophoneRecordingEnd end,
                                         bool live);

// One microphone stream (v3 section 4, row 1). |channels| is the device's;
// Started must keep it (clarification 4).
struct MicrophoneStreamInfo {
  guest::Owner owner;
  std::string device;
  int channels = 1;
  uint64_t request_id = 0;
};

// The app's microphone provider, called on the binding sequence. Requests go
// through the view's DeviceRequests. Request, stream and unbind outcomes
// follow v3: one request end per request, one stream end per stream, then
// OnUnbound last.
class MicrophoneProvider : public virtual DeviceRequestProvider {
 public:
  ~MicrophoneProvider() override = default;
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
    // A packet left the transport: one more slot is free (FreeSlots + 1).
    base::RepeatingClosure freed;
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
  // A registered endpoint's echo reference: the app's playout |reference|,
  // or Chromium's native render reference when empty (v3 section 5).
  virtual void SetReference(base::UnguessableToken endpoint,
                            base::UnguessableToken reference) {}
};

// An audio stream's end accounting (2A (j), (n), (o)): the ingress results
// the browser observed and the app's loss that no packet carried. Every
// audio kind takes it synchronously as the stream retires, before its
// transport forgets the endpoint and before the posted OnStreamEnded.
struct AudioStreamAccounting {
  MicrophoneIngressAccounting ingress;
  MicrophonePacketGap app_pending;
};
AudioStreamAccounting TakeAudioStreamAccounting(
    const MicrophoneTransport& transport,
    base::UnguessableToken endpoint,
    const AudioStreamFront* front);

// Records an audio packet rejected before native recording started so its
// loss is counted in ingress accounting and carried as a gap into later audio.
void RecordPreRecordingDrop(MicrophonePacketGap* pending_gap,
                            uint64_t* dropped,
                            const MicrophonePacket& packet);
void AttachPreRecordingGap(MicrophonePacketGap* pending_gap,
                           MicrophonePacket* packet);

// One per view. Only the view's native adapter may mint or retire documents.
// Document retirement must be driven by exact browser-document lifetime, not
// main-frame state or picture generations. Requests are the view's
// DeviceRequests; this broker keeps the grants and the streams, and reports
// a stream live once the provider started it and the utility registered it.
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
  MicrophoneBroker(std::shared_ptr<CaptureViewOwner> owner,
                   std::unique_ptr<MicrophoneTransport> transport);
  // Binding again replaces the provider: the old binding is unbound first.
  Binding Bind(std::shared_ptr<MicrophoneProvider> provider);
  // Pending requests end CANCELLED/UNBOUND, streams UNBOUND, grants are
  // dropped, then the provider gets OnUnbound.
  void Unbind(Binding binding);
  // An accepted catalog advances the view's catalog generation (decision
  // (f)); a rejected one changes nothing.
  bool SetCatalog(Binding binding, std::vector<MicrophoneDevice> devices);
  std::vector<Entry> Catalog() const;

  bool HasConsent(Document document, const std::string& catalog_id) const;
  // True when |document| currently holds any active microphone grant.
  bool HasAnyGrant(Document document) const;
  // Revokes the document's microphone grants; its streams end REVOKED.
  void RevokeGrants(Binding binding, Document document);
  // v3 section 5: the binding's echo reference for its microphone streams,
  // live ones included; null returns them to Chromium's native reference.
  // The binding keeps |reference| while it is set.
  bool SetPlayoutReference(Binding binding,
                           scoped_refptr<PlayoutReference> reference);

  // The request phase's half (DeviceRequests). The bound provider, or null.
  std::shared_ptr<DeviceRequestProvider> request_provider() const;
  // Catalog and provider IDs of one device; empty when it isn't listed.
  std::string ProviderId(const std::string& catalog_id) const;
  std::string CatalogId(const std::string& provider_id) const;
  bool Grant(Document document, const std::string& catalog_id);
  // Starts one stream on a granted device; an empty endpoint when refused.
  Endpoint StartRequested(Document document,
                          const std::string& catalog_id,
                          uint64_t request_id,
                          CaptureStreamObserver observer);
  // The page's release of a stream, with its recorded reason (decision d).
  void PageStop(Endpoint endpoint, CaptureStopReason reason);
  // Ends a stream with |reason|; a pending start fails with |failure|.
  void End(Endpoint endpoint,
           CaptureEndReason reason,
           CaptureStartFailure failure = CaptureStartFailure::kError);
  // Runs as the provider unbinds or the view closes, before OnUnbound.
  base::CallbackListSubscription ObserveUnbind(
      base::RepeatingCallback<void(CaptureEndReason)> callback);
  // Clarification 9: runs when SetCatalog or Unbind changes the page-visible
  // microphone list (add, remove, label change, reorder), after grants and
  // streams reflect the new catalog.
  base::CallbackListSubscription ObserveCatalogChanged(
      base::RepeatingCallback<void(const std::vector<Entry>&)> callback);
  base::WeakPtr<MicrophoneBroker> GetWeakPtr() {
    return weak_factory_.GetWeakPtr();
  }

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
  enum class Stage { kPending, kRegistering, kLive };
  struct Stream {
    MicrophoneStreamInfo info;
    std::string catalog_id;
    std::shared_ptr<MicrophoneProvider> provider;
    scoped_refptr<AudioStreamStart> reply;
    CaptureStreamObserver observer;
    guest::ViewReferee::Ticket ticket;
    Stage stage = Stage::kPending;
    bool recording = false;
    bool muted = false;
    bool pending_device_error = false;
    uint64_t pre_recording_drops = 0;
    MicrophonePacketGap pre_recording_gap;
    // The app's any-thread writer (gap 5); re-chunks once Started.
    scoped_refptr<AudioStreamFront> front;
    CaptureStopReason stop_reason = CaptureStopReason::kUnspecified;
    CaptureEndReason end_reason = CaptureEndReason::kDocumentEnded;
    CaptureStartFailure failure = CaptureStartFailure::kError;
  };

  const Device* FindDevice(const std::string& catalog_id) const;
  const Device* FindProviderDevice(const std::string& id) const;
  Stream* FindLive(Endpoint endpoint);
  Endpoint FindStream(uint64_t stream_id) const;
  void OnStartAnswer(Endpoint endpoint, AudioStreamStart::Result result);
  void OnRegistered(Endpoint endpoint, bool registered);
  void OnRecordingStarted(Endpoint endpoint);
  // The front's packets of one write, and a transport slot freed again.
  void OnFrontPackets(Endpoint endpoint,
                      std::vector<MicrophonePacket> packets,
                      MicrophonePacketGap gap);
  void OnSlotFreed(Endpoint endpoint);
  void OnRecordingEnded(Endpoint endpoint, MicrophoneRecordingEnd end);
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
  std::map<Endpoint, Stream> streams_;
  scoped_refptr<PlayoutReference> reference_;
  base::RepeatingCallbackList<void(CaptureEndReason)> unbinding_;
  base::RepeatingCallbackList<void(const std::vector<Entry>&)> catalog_changed_;
  bool closed_ = false;
  SEQUENCE_CHECKER(sequence_checker_);
  base::CallbackListSubscription document_retirement_;
  base::CallbackListSubscription view_closed_;
  base::WeakPtrFactory<MicrophoneBroker> weak_factory_{this};
};

// Clarification 9: true when the page-visible microphone list changed (device
// added, removed, reordered, ID or label changed).
bool HasVisibleMicrophoneCatalogChanged(
    base::span<const MicrophoneBroker::Entry> before,
    base::span<const MicrophoneBroker::Entry> after);

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_MICROPHONE_BROKER_H_
