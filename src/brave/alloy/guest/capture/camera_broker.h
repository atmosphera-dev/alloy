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
#include "brave/alloy/guest/capture/camera_stream_start.h"
#include "brave/alloy/guest/capture/capture_release.h"
#include "brave/alloy/guest/capture/capture_view_owner.h"

namespace alloy::capture {

enum class CameraEndReason {
  kPageAborted,
  kTrackStopped,
  kDocumentEnded,
  kRevoked,
  kDeviceRemoved,
  kUnbound,
  kViewClosed,
  kDisconnected,
  kStartFailed,
  kDeviceError,
  kReconfigure,
  kProtocolFault,
};

enum class CameraRequestOutcome { kAdmitted, kDenied, kCancelled, kFailed };

// How a renderer-side stop ends a camera stream. Without a page reason the
// renderer side went away (crash, kill, lost pipe), so its document ended.
// A page stop before the stream is live abandons the pending start.
CameraEndReason CameraEndForPageStop(CaptureStopReason reason, bool live);
// The same for a request that is still waiting for consent.
CameraEndReason CameraRequestCancelForPageStop(CaptureStopReason reason);

struct CameraStreamInfo {
  guest::Owner owner;
  std::string device;
  CameraFormat requested_format;
  // Frozen on admission; catalog updates don't alter an admitted stream.
  std::vector<CameraFormat> formats;
  uint64_t request_id = 0;
};

struct CameraRequestInfo {
  guest::Owner owner;
  std::string origin;
  std::string embedding_origin;
  bool main_frame;
  bool user_gesture;
  std::vector<std::string> candidates;
};

// The internal adapter keeps this handle on the binding sequence. Dropping an
// unanswered handle denies the request; the answer is always delivered later.
class CameraConsent {
 public:
  using Answer = base::OnceCallback<void(std::optional<std::string>)>;
  CameraConsent(std::vector<std::string> candidates, Answer answer);
  ~CameraConsent();
  bool Allow(const std::string& id);
  void Deny();
  void Cancel();

 private:
  const std::vector<std::string> candidates_;
  Answer answer_;
};

class CameraProvider {
 public:
  virtual ~CameraProvider() = default;
  virtual void OnCaptureRequest(const CameraRequestInfo& info,
                                std::shared_ptr<CameraConsent> consent) = 0;
  virtual void OnCaptureRequestEnded(uint64_t request_id,
                                     CameraRequestOutcome outcome,
                                     CameraEndReason cancel_reason) = 0;
  virtual void OnStreamStart(const CameraStreamInfo& info,
                             scoped_refptr<CameraStreamStart> reply) = 0;
  virtual void OnStreamEnded(uint64_t stream_id, CameraEndReason reason) = 0;
  virtual void OnUnbound() = 0;
};

// Lives on the broker sequence. A Revoke after Register invalidates even a
// registration that hasn't replied yet. No retired endpoint may be reused.
class CameraTransport {
 public:
  using Endpoint = base::UnguessableToken;
  virtual ~CameraTransport() = default;
  virtual void Register(Endpoint endpoint,
                        const CameraStreamInfo& info,
                        CameraStartSettings settings,
                        base::OnceCallback<void(bool)> ready) = 0;
  virtual void Revoke(Endpoint endpoint) = 0;
};

// The stream half of one camera binding. The view admits a request before
// handing its exact owner to Start. Only the Ready callback can publish the
// endpoint to Chromium; Start's return value is for browser-side retirement.
class CameraBroker {
 public:
  using Endpoint = CameraTransport::Endpoint;
  using Ready = base::OnceCallback<
      void(base::expected<Endpoint, CameraStartFailure>)>;
  using RequestReady = base::OnceCallback<void(
      base::expected<Endpoint, CameraStartFailure>, std::string)>;

  CameraBroker(std::shared_ptr<CameraProvider> provider,
               std::unique_ptr<CameraTransport> transport,
               std::shared_ptr<CaptureViewOwner> owner);
  ~CameraBroker();

  bool Grant(CaptureViewOwner::Document document, const std::string& device);
  bool HasGrant(CaptureViewOwner::Document document,
                const std::string& device) const;
  void RevokeGrants(CaptureViewOwner::Document document);
  void RemoveDevice(const std::string& device);

  CaptureRelease Request(CaptureViewOwner::Document document,
                                    CameraRequestInfo info,
                                    std::vector<CameraStreamInfo> candidates,
                                    RequestReady ready);

  Endpoint Start(CaptureViewOwner::Document document,
                 CameraStreamInfo info, Ready ready);
  void PageStop(Endpoint endpoint,
                CaptureStopReason reason = CaptureStopReason::kUnspecified);
  void Retire(Endpoint endpoint, CameraEndReason reason);
  void Unbind(CameraEndReason reason = CameraEndReason::kUnbound);
  void DeviceError(Endpoint endpoint);

 private:
  struct RequestState {
    guest::Owner owner;
    guest::ViewReferee::Ticket ticket;
    std::weak_ptr<CameraConsent> consent;
    std::vector<CameraStreamInfo> candidates;
    RequestReady ready;
    CameraRequestOutcome outcome = CameraRequestOutcome::kCancelled;
    CameraEndReason cancel_reason = CameraEndReason::kDocumentEnded;
  };
  enum class Stage { kPending, kRegistering, kLive };
  struct Stream {
    CameraStreamInfo info;
    scoped_refptr<CameraStreamStart> reply;
    Ready ready;
    guest::ViewReferee::Ticket ticket;
    Stage stage = Stage::kPending;
    CameraEndReason end_reason = CameraEndReason::kDocumentEnded;
    CameraStartFailure failure = CameraStartFailure::kError;
  };

  void OnStartAnswer(Endpoint endpoint, CameraStreamStart::Result result);
  void OnConsent(Endpoint endpoint, std::optional<std::string> id);
  void OnRequestEnded(Endpoint endpoint);
  void StartEndpoint(Endpoint endpoint,
                     CaptureViewOwner::Document document,
                     CameraStreamInfo info, Ready ready);
  void OnRegistered(Endpoint endpoint, bool registered);
  void End(Endpoint endpoint,
           CameraEndReason reason,
           CameraStartFailure failure = CameraStartFailure::kError);
  void OnTicketEnded(Endpoint endpoint);
  void ForgetDocument(CaptureViewOwner::Document document);
  void RetireMatchingStreams(
      base::FunctionRef<bool(const CameraStreamInfo&)> matches,
      CameraEndReason reason);

  const scoped_refptr<base::SequencedTaskRunner> runner_;
  std::shared_ptr<CameraProvider> provider_;
  const std::unique_ptr<CameraTransport> transport_;
  const std::shared_ptr<CaptureViewOwner> owner_;
  std::map<CaptureViewOwner::Document, std::set<std::string>> grants_;
  std::map<Endpoint, RequestState> requests_;
  std::map<Endpoint, Stream> streams_;
  SEQUENCE_CHECKER(sequence_checker_);
  base::CallbackListSubscription document_retirement_;
  base::CallbackListSubscription view_closed_;
  base::WeakPtrFactory<CameraBroker> weak_factory_{this};
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_CAMERA_BROKER_H_
