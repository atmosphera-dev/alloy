// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_DEVICE_REQUESTS_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_DEVICE_REQUESTS_H_

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/callback_list.h"
#include "base/containers/span.h"
#include "base/functional/function_ref.h"
#include "base/functional/callback.h"
#include "base/memory/weak_ptr.h"
#include "base/sequence_checker.h"
#include "base/task/sequenced_task_runner.h"
#include "base/types/expected.h"
#include "base/unguessable_token.h"
#include "brave/alloy/guest/capture/camera_broker.h"
#include "brave/alloy/guest/capture/capture_outcomes.h"
#include "brave/alloy/guest/capture/capture_release.h"
#include "brave/alloy/guest/capture/capture_view_owner.h"
#include "brave/alloy/guest/capture/device_consent.h"

namespace alloy::capture {

class MicrophoneBroker;

enum class DeviceKind { kMicrophone, kCamera };

// The page-facing failure of a request the provider didn't admit.
CaptureStartFailure RequestFailure(CaptureRequestOutcome outcome);

// Decision (f): the microphones a request may get, as catalog IDs. Blink
// lists every catalog device that meets the page's constraints (only the
// requested ones when the request is exact), best first; that list, kept to
// the live catalog, in Blink's order. Every catalog device when Blink lists
// none.
std::vector<std::string> MicrophoneCandidates(
    base::span<const std::string> catalog,
    base::span<const std::string> eligible);

// The requested devices of the kinds a request asks the app for, the
// microphones as the app's IDs (|microphone_id|; unknown ones dropped). A
// kind not asked reports nothing, not even exactness.
RequestedDevices ScopeRequestedDevices(
    RequestedDevices requested,
    bool microphone,
    bool camera,
    base::FunctionRef<std::string(const std::string&)> microphone_id);

// The request phase of the microphone and the camera for one view (v3
// section 3). One request asks the provider once, for every kind the page
// wants that holds no grant yet, one device per kind (both or deny). The
// kind brokers keep grants and streams; this phase starts the request's
// streams and publishes them to the page only once all are live. Before
// that, the first stream to end ends the others with its reason and start
// failure, so a start failure ends them all START_FAILED and the page gets
// the failing start's error (clarifications 5 and 6). Once published, each
// stream ends on its own.
class DeviceRequests {
 public:
  using Document = CaptureViewOwner::Document;
  using Endpoint = base::UnguessableToken;
  struct Granted {
    Endpoint microphone;  // Empty unless the page asked for a microphone.
    std::string microphone_id;
    Endpoint camera;  // Empty unless the page asked for a camera.
    std::string camera_id;
  };
  using Ready =
      base::OnceCallback<void(base::expected<Granted, CaptureStartFailure>)>;
  // Catalog IDs the page may get, its choice first; cameras with the format
  // Chromium selected. An empty list: the page didn't ask for that kind.
  struct Candidates {
    std::vector<std::string> microphones;
    std::vector<CameraStreamInfo> cameras;
  };
  // Each covers the pending request, then its kind's stream.
  struct Releases {
    CaptureRelease microphone;
    CaptureRelease camera;
  };

  explicit DeviceRequests(std::shared_ptr<CaptureViewOwner> owner);
  ~DeviceRequests();

  void SetMicrophone(base::WeakPtr<MicrophoneBroker> broker);
  void SetCamera(base::WeakPtr<CameraBroker> broker);

  // |info| carries the request's origins, gesture and requested devices (as
  // catalog IDs); the candidate lists, the scoped requested devices and the
  // catalog generation are filled in here.
  Releases Request(Document document,
                   DeviceRequestInfo info,
                   Candidates candidates,
                   Ready ready);
  // A camera left the catalog: pending requests no longer offer it.
  void RemoveCamera(const std::string& device);

  base::WeakPtr<DeviceRequests> GetWeakPtr() {
    return weak_factory_.GetWeakPtr();
  }

 private:
  struct Member {
    bool requested = false;
    std::string id;  // The catalog ID once chosen.
    Endpoint endpoint;
    bool live = false;
    bool ended = false;
  };
  struct Record {
    guest::Owner owner;
    std::optional<guest::ViewReferee::Ticket> ticket;  // When asked.
    std::weak_ptr<DeviceConsent> consent;
    std::shared_ptr<DeviceRequestProvider> provider;
    Candidates candidates;
    Ready ready;
    CaptureRequestOutcome outcome = CaptureRequestOutcome::kCancelled;
    CaptureEndReason cancel_reason = CaptureEndReason::kDocumentEnded;
    Member microphone;
    Member camera;
    bool published = false;
    bool failed = false;
    int releases = 0;
  };

  Record* Find(Endpoint key);
  bool AskPending(const Record& record) const;
  void OnConsent(Endpoint key, std::optional<DeviceSelection> selection);
  void OnRequestEnded(Endpoint key);
  void Start(Endpoint key, Document document, uint64_t request_id);
  void OnLive(Endpoint key, DeviceKind kind, Endpoint endpoint);
  void OnEnded(Endpoint key,
               DeviceKind kind,
               CaptureEndReason reason,
               CaptureStartFailure failure);
  void Fail(Record& record, CaptureEndReason reason, CaptureStartFailure failure);
  void PageStop(Endpoint key, DeviceKind kind, CaptureStopReason reason);
  void CancelKind(DeviceKind kind, CaptureEndReason reason);
  void EndMember(DeviceKind kind,
                 const Member& member,
                 CaptureEndReason reason,
                 CaptureStartFailure failure);
  void MaybeForget(Endpoint key);

  const scoped_refptr<base::SequencedTaskRunner> runner_;
  const std::shared_ptr<CaptureViewOwner> owner_;
  base::WeakPtr<MicrophoneBroker> microphone_;
  base::WeakPtr<CameraBroker> camera_;
  base::CallbackListSubscription microphone_unbind_;
  base::CallbackListSubscription camera_unbind_;
  std::map<Endpoint, Record> records_;
  SEQUENCE_CHECKER(sequence_checker_);
  base::WeakPtrFactory<DeviceRequests> weak_factory_{this};
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_DEVICE_REQUESTS_H_
