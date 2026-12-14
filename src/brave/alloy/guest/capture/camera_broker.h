// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_CAMERA_BROKER_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_CAMERA_BROKER_H_

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "base/functional/function_ref.h"
#include "base/functional/callback_helpers.h"
#include "base/memory/weak_ptr.h"
#include "base/sequence_checker.h"
#include "base/unguessable_token.h"
#include "brave/alloy/guest/capture/video_stream_start.h"
#include "brave/alloy/guest/capture/camera_catalog.h"
#include "brave/alloy/guest/capture/capture_outcomes.h"
#include "brave/alloy/guest/capture/capture_release.h"
#include "brave/alloy/guest/capture/capture_view_owner.h"
#include "brave/alloy/guest/capture/device_consent.h"

namespace alloy::capture {

struct CameraStreamInfo {
  guest::Owner owner;
  std::string device;
  VideoStreamFormat requested_format;
  // Frozen on admission; catalog updates don't alter an admitted stream.
  std::vector<VideoStreamFormat> formats;
  uint64_t request_id = 0;
};

// Requests go through the view's DeviceRequests.
class CameraProvider : public virtual DeviceRequestProvider {
 public:
  ~CameraProvider() override = default;
  virtual void OnStreamStart(const CameraStreamInfo& info,
                             scoped_refptr<VideoStreamStart> reply) = 0;
  virtual void OnStreamEnded(uint64_t stream_id, CaptureEndReason reason) = 0;
  virtual void OnUnbound() = 0;
};

// Lives on the broker sequence. A Revoke after Register invalidates even a
// registration that hasn't replied yet. No retired endpoint may be reused.
class CameraTransport {
 public:
  using Endpoint = base::UnguessableToken;
  virtual ~CameraTransport() = default;
  // The new stream's any-thread frame slots (gap 5), attached to its start
  // and handed back with its registration; null where the app's frames
  // don't come through this transport (the guest view's host side).
  virtual scoped_refptr<VideoStreamFront> MakeFront(
      Endpoint endpoint,
      const CameraStreamInfo& info) = 0;
  virtual void Register(Endpoint endpoint,
                        const CameraStreamInfo& info,
                        VideoStartSettings settings,
                        scoped_refptr<VideoStreamFront> front,
                        base::OnceCallback<void(bool)> ready) = 0;
  // A registered endpoint takes a new stream (RECONFIGURE): the page's
  // device stays; frames of the old stream are refused from now on.
  virtual void Reconfigure(Endpoint endpoint,
                           const CameraStreamInfo& info,
                           VideoStartSettings settings,
                           scoped_refptr<VideoStreamFront> front,
                           base::OnceCallback<void(bool)> ready) = 0;
  virtual void Revoke(Endpoint endpoint) = 0;
};

// The grant and stream half of one camera binding. Requests are the view's
// DeviceRequests; a stream is reported live once the provider started it and
// the transport registered it.
class CameraBroker {
 public:
  using Endpoint = CameraTransport::Endpoint;

  CameraBroker(std::shared_ptr<CameraProvider> provider,
               std::unique_ptr<CameraTransport> transport,
               std::shared_ptr<CaptureViewOwner> owner);
  ~CameraBroker();

  bool Grant(CaptureViewOwner::Document document, const std::string& device);
  bool HasGrant(CaptureViewOwner::Document document,
                const std::string& device) const;
  // True when |document| currently holds any active camera grant.
  bool HasAnyGrant(CaptureViewOwner::Document document) const;
  void RevokeGrants(CaptureViewOwner::Document document);
  void RemoveDevice(const std::string& device);
  // The view accepted a new camera catalog (v3 section 2, row 4): every
  // device of |removed| is removed (RemoveDevice) and the view's catalog
  // generation advances (decision (f)).
  void CatalogReplaced(const std::vector<std::string>& removed);

  // The bound provider, or null once unbound.
  std::shared_ptr<DeviceRequestProvider> request_provider() const;
  // Starts one stream on a granted device; an empty endpoint when refused.
  Endpoint StartRequested(CaptureViewOwner::Document document,
                          CameraStreamInfo info,
                          CaptureStreamObserver observer);
  void PageStop(Endpoint endpoint,
                CaptureStopReason reason = CaptureStopReason::kUnspecified);
  void Retire(Endpoint endpoint, CaptureEndReason reason);
  // Chromium restarts the page's device in another of its formats
  // (applyConstraints): the stream ends RECONFIGURE and a new stream starts
  // in |requested| on the same endpoint. False when the stream isn't live,
  // keeps its format or |requested| isn't one of the device's formats.
  bool Reconfigure(Endpoint endpoint, const media::VideoCaptureFormat& requested);
  // Ends a stream with |reason|; a pending start fails with |failure|.
  void End(Endpoint endpoint,
           CaptureEndReason reason,
           CaptureStartFailure failure = CaptureStartFailure::kError);
  void Unbind(CaptureEndReason reason = CaptureEndReason::kUnbound);
  void DeviceError(Endpoint endpoint);
  // The app's End() (v3 section 4, row 6): the stream ends REVOKED and the
  // document's grant for its device is revoked. False for an unknown or
  // ended stream.
  bool EndStream(uint64_t stream_id);
  // A later Fail from the app: the live stream ends DEVICE_ERROR, and the
  // grant stays (v3 section 4, row 2). False unless the stream is live.
  bool DeviceError(uint64_t stream_id);
  // Runs as the provider unbinds or the view closes, before OnUnbound.
  base::CallbackListSubscription ObserveUnbind(
      base::RepeatingCallback<void(CaptureEndReason)> callback);
  base::WeakPtr<CameraBroker> GetWeakPtr() {
    return weak_factory_.GetWeakPtr();
  }

 private:
  enum class Stage { kPending, kRegistering, kLive };
  // The endpoint of the unended stream |stream_id|, if any.
  std::optional<Endpoint> FindStream(uint64_t stream_id) const;
  struct Stream {
    CameraStreamInfo info;
    scoped_refptr<VideoStreamStart> reply;
    CaptureStreamObserver observer;
    guest::ViewReferee::Ticket ticket;
    // The transport's front for the app's frames, if any; ends with it.
    scoped_refptr<VideoStreamFront> front;
    Stage stage = Stage::kPending;
    CaptureEndReason end_reason = CaptureEndReason::kDocumentEnded;
    CaptureStartFailure failure = CaptureStartFailure::kError;
    // A stream started by Reconfigure, on an endpoint already registered.
    bool reconfigured = false;
    // Set as a stream ends for Reconfigure: its endpoint carries on.
    bool keep_endpoint = false;
    // Late device error reported while registration is still in flight.
    bool pending_device_error = false;
  };

  // A stream's pending start, with the transport's front attached.
  Stream MakeStream(Endpoint endpoint,
                    const CameraStreamInfo& info,
                    CaptureStreamObserver observer,
                    guest::ViewReferee::Ticket ticket);
  void OnStartAnswer(Endpoint endpoint, VideoStreamStart::Result result);
  void OnRegistered(Endpoint endpoint, bool registered);
  void OnTicketEnded(Endpoint endpoint);
  void ForgetDocument(CaptureViewOwner::Document document);
  void RetireMatchingStreams(
      base::FunctionRef<bool(const CameraStreamInfo&)> matches,
      CaptureEndReason reason);

  const scoped_refptr<base::SequencedTaskRunner> runner_;
  std::shared_ptr<CameraProvider> provider_;
  const std::unique_ptr<CameraTransport> transport_;
  const std::shared_ptr<CaptureViewOwner> owner_;
  std::map<CaptureViewOwner::Document, std::set<std::string>> grants_;
  std::map<Endpoint, Stream> streams_;
  base::RepeatingCallbackList<void(CaptureEndReason)> unbinding_;
  SEQUENCE_CHECKER(sequence_checker_);
  base::CallbackListSubscription document_retirement_;
  base::CallbackListSubscription view_closed_;
  base::WeakPtrFactory<CameraBroker> weak_factory_{this};
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_CAMERA_BROKER_H_
