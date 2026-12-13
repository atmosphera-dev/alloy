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
#include "base/memory/ref_counted.h"
#include "base/memory/weak_ptr.h"
#include "base/sequence_checker.h"
#include "base/time/time.h"
#include "base/unguessable_token.h"
#include "brave/alloy/guest/capture/capture_release.h"
#include "brave/alloy/guest/capture/capture_view_owner.h"
#include "brave/alloy/guest/capture/microphone_packet_delivery.h"

namespace alloy::capture {

struct MicrophoneDevice {
  // Provider-local identity, never exposed to the page.
  std::string id;
  std::string label;
  int channels = 1;
};

// The audio capacity when the app names none, in 10 ms packets (v3 4.2).
inline constexpr size_t kDefaultAudioCapacity = 8;

struct MicrophonePacket {
  std::vector<float> planar_pcm;
  // In the browser TimeTicks domain. The transport maps source time once, if
  // necessary; the broker never substitutes arrival time.
  base::TimeTicks first_sample;
  base::TimeDelta gap_duration;
  unsigned int gap_count = 0;
};

// Decision (e): a stream that closed without a page reason ends its document;
// only a lost AudioService pipe is a device error.
CaptureStopReason MicrophoneRecordingEndReason(MicrophoneRecordingEnd end);

// Internal, sequence-affine sink. A regular provider calls it on browser UI;
// a remote adapter delivers on the same sequence. A packet owns its samples
// whether it is accepted or rejected. No producer can address a successor.
using MicrophoneSamples = base::RepeatingCallback<bool(MicrophonePacket)>;

class MicrophoneProvider {
 public:
  virtual ~MicrophoneProvider() = default;
  virtual void RequestConsent(guest::Owner owner,
                              std::string origin,
                              std::string device,
                              base::OnceCallback<void(bool)> reply) = 0;
  virtual void Start(guest::Owner owner,
                     std::string device,
                     MicrophoneSamples samples) = 0;
  virtual void Stop(guest::Owner owner) = 0;
  virtual void StartWithFaultHandler(guest::Owner owner,
                                     std::string device,
                                     MicrophoneSamples samples,
                                     base::OnceClosure fault) {
    Start(owner, std::move(device), std::move(samples));
  }
  virtual void Retire(guest::Owner owner,
                      bool started,
                      bool accounting_incomplete,
                      MicrophoneIngressAccounting ingress,
                      CaptureStopReason reason) {
    if (started) Stop(owner);
  }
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
};

// One per view. Only the view's native adapter may mint or retire documents.
// Document retirement must be driven by exact browser-document lifetime, not
// main-frame state or picture generations.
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
  enum class Result { kAllowed, kUnavailable, kDenied, kRetired };
  using Ready = base::OnceCallback<void(Result, Endpoint)>;

  MicrophoneBroker(std::shared_ptr<CaptureViewOwner> owner,
                   std::unique_ptr<MicrophoneTransport> transport);
  Binding Bind(std::shared_ptr<MicrophoneProvider> provider);
  void Unbind(Binding binding);
  bool SetCatalog(Binding binding, std::vector<MicrophoneDevice> devices);
  std::vector<Entry> Catalog() const;

  bool HasConsent(Document document, const std::string& catalog_id) const;
  void Revoke(Binding binding, Document document, const std::string& device);
  void Request(Document document,
               std::string origin,
               const std::string& catalog_id,
               Ready ready);

  // Utility readiness and end signals, forwarded by the browser adapter.
  void Start(Endpoint endpoint);
  void Stop(Endpoint endpoint);
  // Prepare only this endpoint. An intentional stop must not consume its
  // ticket until the recording ends (or another retirement wins).
  void RecordStop(Endpoint endpoint, CaptureStopReason reason);
  // The UI request for this endpoint was released. A page reason is recorded
  // and the stream end retires the ticket. Without one, the renderer side is
  // gone: retire now as a document end (decision e).
  void ReleaseEndpoint(Endpoint endpoint, CaptureStopReason reason);
  void Close();

 private:
  friend class base::RefCounted<MicrophoneBroker>;
  ~MicrophoneBroker();

  struct Device {
    MicrophoneDevice provider_device;
    std::string catalog_id;
  };
  enum class Stage { kConsent, kRegistering, kRegistered, kStarted };
  struct Session {
    guest::Owner owner;
    guest::ViewReferee::Ticket ticket;
    std::shared_ptr<MicrophoneProvider> provider;
    std::string device;
    std::string catalog_id;
    int channels;
    Ready ready;
    Stage stage = Stage::kConsent;
    Result rejection = Result::kRetired;
    CaptureStopReason stop_reason = CaptureStopReason::kUnspecified;
  };

  const Device* FindDevice(const std::string& catalog_id) const;
  Session* FindLiveSession(Endpoint endpoint);
  void OnConsent(Endpoint endpoint, bool allowed);
  void OnRegistered(Endpoint endpoint, bool registered);
  void OnRecordingEnded(Endpoint endpoint, MicrophoneRecordingEnd end);
  void OnProviderFault(Endpoint endpoint);
  bool OnSamples(Endpoint endpoint, MicrophonePacket packet);
  void End(Endpoint endpoint);
  void RetireSessions(const std::set<std::string>* removed, Document document);
  void RemoveGrants(const std::set<std::string>& removed);
  void RemoveDocumentGrants(Document document);
  void OnViewClosed();

  const std::shared_ptr<CaptureViewOwner> owner_;
  const std::unique_ptr<MicrophoneTransport> transport_;
  Binding binding_;
  std::shared_ptr<MicrophoneProvider> provider_;
  std::vector<Device> catalog_;
  std::map<Document, std::set<std::string>> grants_;
  std::map<Endpoint, Session> sessions_;
  bool closed_ = false;
  SEQUENCE_CHECKER(sequence_checker_);
  base::CallbackListSubscription document_retirement_;
  base::CallbackListSubscription view_closed_;
  base::WeakPtrFactory<MicrophoneBroker> weak_factory_{this};
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_MICROPHONE_BROKER_H_
