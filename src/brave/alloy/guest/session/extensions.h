// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_SESSION_EXTENSIONS_H_
#define BRAVE_ALLOY_GUEST_SESSION_EXTENSIONS_H_

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <map>
#include <optional>
#include <string>
#include <vector>
#include "brave/alloy/guest/providers.h"
#include "brave/alloy/guest/stream/resource_lane.h"
#include "brave/alloy/guest/stream/interaction.h"
#include "brave/alloy/status/data_readiness.h"

namespace alloy::guest {
class ViewReferee;
inline constexpr char kGuardedInputOperation[] = "target-input";
inline constexpr char kGuardedPublicationOperation[] = "complete-publication-ui";
inline constexpr char kMicrophoneRingOperation[] = "microphone-ring";
inline constexpr char kCameraFrameOperation[] = "camera-frame";
inline constexpr char kDisplayFrameOperation[] = "display-frame";
inline constexpr char kDisplayAudioRingOperation[] = "display-audio-ring";
// A binding's playout reference (v3 section 5): its sealed ring, its
// packets, its marks and its detach.
inline constexpr char kPlayoutReferenceRingOperation[] = "playout-reference-ring";
inline constexpr char kPlayoutReferencePacketOperation[] =
    "playout-reference-packet";
inline constexpr char kPlayoutReferenceMarkOperation[] = "playout-reference-mark";
inline constexpr char kPlayoutReferenceDetachOperation[] =
    "playout-reference-detach";
// Capture calls paired with exactly one app FD on the resource lane: the
// microphone's, a display audio stream's or a playout reference's sealed
// ring, or one sealed camera or display slot per submitted frame.
inline bool IsCaptureResource(Feature feature, std::string_view operation) {
  return feature == Feature::kCapture &&
         (operation == kMicrophoneRingOperation ||
          operation == kCameraFrameOperation ||
          operation == kDisplayFrameOperation ||
          operation == kDisplayAudioRingOperation ||
          operation == kPlayoutReferenceRingOperation);
}
// These calls publish an exact interaction receipt if they reach native
// arbitration. Calls refused before admission still complete by reply alone.
// The capture binding's calls (Note (6)): the bind's clock, the catalogs, the
// display bind, unbind, revoke and the playout reference's calls (its ring
// is the only view-scoped resource). They belong to the view's binding, not
// to a document.
inline constexpr char kCaptureClockOperation[] = "capture-clock";
inline constexpr char kMicrophoneCatalogOperation[] = "microphone-catalog";
inline constexpr char kCameraCatalogOperation[] = "camera-catalog";
inline constexpr char kDisplayBindOperation[] = "display-bind";
inline constexpr char kCaptureUnbindOperation[] = "capture-unbind";
inline constexpr char kCaptureRevokeOperation[] = "capture-revoke";
// View-scoped calls: both session ends admit and complete every capture call
// for any live view, whatever its current outer document, so cancelled or
// HTTP 204 navigations changing outer owner_ never cancel in-flight audio
// packet replies or release mapped camera/display frame slots early. Capture
// brokers and hosts enforce exact inner stream/document ticket ownership.
// Only the view's retirement ends them.
inline constexpr char kGetStatusReadiness[] = "get-data-readiness";
inline constexpr char kObserveStatusReadiness[] = "observe-data-readiness";
inline constexpr char kStatusReadinessChanged[] = "data-readiness-changed";
inline constexpr char kGetStatusProtection[] = "get-effective-protection";
// An endpoint's start and its settings belong to the view as well: a start that
// a navigation overtakes must still start the endpoint, for the new document.
inline bool IsEndpointSetup(Feature feature, std::string_view operation) {
  switch (feature) {
    case Feature::kStream: return operation == "start" || operation == "configure";
    case Feature::kAccessibility:
      return operation == "start" || operation == "resync" || operation == "taken" ||
          operation == "pause" || operation == "resume";
    case Feature::kIntegration:
      return operation == "start" || operation == "stop" || operation == "clipboard-changed";
    case Feature::kMedia:
      return operation == "start" || operation == "stop" || operation == "clock";
    default: return false;
  }
}
inline bool IsViewScopedCall(Feature feature, std::string_view operation) {
  return ((feature == Feature::kCapture || feature == Feature::kDevTools) &&
          !operation.empty()) ||
         (feature == Feature::kStatus && operation == kGetStatusProtection) ||
         IsEndpointSetup(feature, operation);
}
inline bool IsSessionScopedCall(Feature feature, std::string_view operation) {
  return feature == Feature::kGuard || feature == Feature::kCertificates ||
         (feature == Feature::kStatus &&
          (operation == kGetStatusReadiness ||
           operation == kObserveStatusReadiness));
}
inline bool HasInteractionReceipt(Feature feature, std::string_view operation) {
  return (feature == Feature::kStream && (operation == "input" ||
      operation == kGuardedInputOperation)) ||
      (feature == Feature::kIntegration && (operation == "ui" ||
          operation == "complete-ui" || operation == kGuardedPublicationOperation)) ||
      (feature == Feature::kAccessibility && operation == "action");
}
inline bool IsViewWork(Feature feature, std::string_view operation) {
  return (feature == Feature::kStream && (operation == "input" ||
      operation == kGuardedInputOperation || operation == "presentation-timing")) ||
      (feature == Feature::kIntegration && (operation == "ui" || operation == "complete-ui" ||
          operation == kGuardedPublicationOperation));
}
// One internal route for all extension owners. Public typed adapters receive
// callbacks; they do not know or reach into the session implementation.
// Completion time is on the guest's session clock; zero means no native
// dispatch (for example a locally cancelled, unsent call). Typed producers
// report actual action dispatch separately, never equate completion with effect.
using ExtensionCompletion = std::function<void(ProviderResult, uint64_t, std::string)>;
using ExtensionCall = std::function<bool(Feature, std::string, std::string,
                                        ExtensionCompletion)>;
// Why a view's extension sinks retire: the view closed (the app or the page
// closed it, or its session closed), or the guest connection was lost.
enum class ViewEnd { kClosed, kDisconnected };
// The session's view-cancel reason ("closed", "cancelled", "failed").
ViewEnd ViewEndForCancelReason(std::string_view reason);

// Copied session-control values. These do not depend on the generated CEF
// headers or on any browser/network service implementation types.
struct GuardTrafficSettingState {
  bool enabled = false;
  bool managed = false;
  bool user_modifiable = false;
  bool operator==(const GuardTrafficSettingState&) const = default;
};
using GuardTrafficSettings = std::array<GuardTrafficSettingState, 4>;
inline constexpr uint32_t kGuardUnknownTrafficClass = 9;
inline constexpr uint32_t kGuardOtherBlockReason = 5;
inline constexpr uint32_t kGuardDenyClassMask =
    (1u << kGuardUnknownTrafficClass) - 1;
inline constexpr char kGetGuardTraffic[] = "get-traffic";
inline constexpr char kSetGuardTraffic[] = "set-traffic";
inline constexpr char kSetGuardAdblockMode[] = "set-adblock-mode";
inline constexpr char kSetGuardPolicy[] = "set-parental-policy";
inline constexpr char kObserveGuardEvents[] = "observe-block-events";
inline constexpr char kGuardBlockEvent[] = "block-event";
inline constexpr char kConsumeGuardBlockEvent[] = "consume-block-event";

struct GuardBlockEvent {
  uint64_t subscription = 0;
  uint64_t delivery = 0;
  uint32_t traffic_class = 0;
  uint32_t reason = 0;
  std::string url_or_host;
  std::string entry_point;
  uint32_t dropped_before = 0;
  uint64_t view_id = 0;
  uint64_t document_id = 0;
  bool operator==(const GuardBlockEvent&) const = default;
};

struct GuardParentalPolicy {
  uint32_t denied_classes = 0;
  std::vector<std::string> denied_hosts;
  bool operator==(const GuardParentalPolicy&) const = default;
};

bool PackGuardTrafficSettings(const GuardTrafficSettings& settings,
                              std::string* payload);
bool UnpackGuardTrafficSettings(const std::string& payload,
                                GuardTrafficSettings* settings);
bool PackGuardBlockEvent(const GuardBlockEvent& event, std::string* payload);
bool UnpackGuardBlockEvent(const std::string& payload, GuardBlockEvent* event);
bool PackGuardParentalPolicy(const GuardParentalPolicy& policy,
                             std::string* payload);
bool UnpackGuardParentalPolicy(const std::string& payload,
                                GuardParentalPolicy* policy);

bool PackStatusReadiness(uint64_t subscription,
                         const status::DataReadinessSnapshot& data,
                         std::string* payload);
bool UnpackStatusReadiness(const std::string& payload,
                           uint64_t* subscription,
                           status::DataReadinessSnapshot* data);

// Wire modes are the explicit values in the experimental SDK enums.
struct StatusProtection {
  bool shields_enabled = false;
  uint8_t adblock_mode = 0;
  uint8_t fingerprint_mode = 0;
  bool noscript_enabled = false;
  uint8_t cookie_blocking = 0;
  bool adblock_data_ready = false;
  bool custom_filters_active = false;
  uint8_t embedded_state_scope = 0;
  bool operator==(const StatusProtection&) const = default;
};

bool PackStatusProtection(StatusProtection data, std::string* payload);
bool UnpackStatusProtection(const std::string& payload, StatusProtection* data);

// The client asks for monotonic IDs so an event from a replaced observer
// cannot reach the current one. The owner serializes operations on this slot.
class StatusSubscription {
 public:
  std::optional<uint64_t> Replace(bool bound);
  bool Matches(uint64_t id) const;
  void Retire();

 private:
  uint64_t next_ = 1;
  uint64_t current_ = 0;
};

class ExtensionSink {
 public:
  virtual ~ExtensionSink() = default;
  virtual void Event(Owner owner, std::string operation, std::string payload) = 0;
  virtual void Resource(stream::Resource resource) = 0;
  virtual void OwnerChanged(Owner owner) = 0;
  virtual void ViewRetired(uint64_t view) = 0;
  // Stop admitting content callbacks while terminal native receipts drain.
  virtual void Revoke() { Retire(); }
  virtual void Retire() = 0;
  // The view's retirement with its cause; sinks that report endings to the
  // app take the cause from here.
  virtual void ViewEnded(ViewEnd end) { Retire(); }
  virtual void Wait() = 0;
  // Whether this sink may take over the slot |attached| still holds. Asked
  // under the session's lock; it must not call back into the session.
  virtual bool Replaces(const ExtensionSink* attached) { return false; }
};
// App-side feature state can be shared by views in this one session without
// importing the session consumer or exposing any native pointer over IPC.
class ExtensionClientState {
 public:
  virtual ~ExtensionClientState() = default;
};
struct ExtensionEndpoint {
  ExtensionCall call;
  std::function<bool(Feature, std::shared_ptr<ExtensionSink>)> attach;
  std::function<bool(Feature, Owner, std::string)> release;
  std::function<bool(Feature, Owner, std::string, std::string,
                     ExtensionCompletion)> owned_call;
  // One per-view allocator/tracker for all action producers, not one private
  // counter/feed per stream, menu or AX adapter. Uses the same ordered call lane.
  std::function<uint64_t(Feature, Owner, std::string, stream::InteractionData)> interact;
  std::function<std::shared_ptr<ExtensionClientState>(Feature,
      std::function<std::shared_ptr<ExtensionClientState>()>)> shared_state;
  std::function<uint64_t(Feature, Owner, std::string, stream::InteractionData,
      std::shared_ptr<const base::ScopedFD>)> transient_interact;
  std::function<std::shared_ptr<ViewReferee>()> referee;
  // One capture call paired with one FD; |operation| must be a capture resource.
  std::function<bool(std::string, std::string, base::ScopedFD,
                     ExtensionCompletion)> capture_resource = {};
  // A sink that has finished frees its view's slot for |feature|, so the
  // view can be attached again (DetachExtensionSink).
  std::function<void(Feature, const ExtensionSink*)> detach = {};
};

// The session's attached sinks, by view and feature.
using ExtensionSinks =
    std::map<std::pair<uint64_t, Feature>, std::shared_ptr<ExtensionSink>>;
// Fills |view|'s slot for |feature|. A taken slot refuses |sink| unless it
// replaces the attached one.
bool AttachExtensionSink(ExtensionSinks& sinks, uint64_t view, Feature feature,
                         std::shared_ptr<ExtensionSink> sink);
// Frees |view|'s slot for |feature| only when |sink| is the attached one, so
// a finished binding can't detach a later one. True when it detached.
bool DetachExtensionSink(ExtensionSinks& sinks, uint64_t view, Feature feature,
                         const ExtensionSink* sink);

struct ExtensionRequest {
  Feature feature = Feature::kStream;
  uint64_t id = 0;
  std::string operation;
  std::string payload;
};
bool PackExtension(const ExtensionRequest& request, std::string* payload);
bool UnpackExtension(const std::string& payload, ExtensionRequest* request);
// Whether |payload| fits inside a framed PackExtension envelope even with the
// largest possible 64-bit request ID.
bool FitsExtensionEnvelope(Feature feature,
                           std::string_view operation,
                           const std::string& payload);
bool MatchesResourcePair(const stream::Resource& resource,
                         Owner owner,
                         const ExtensionRequest& call,
                         size_t expected_handles);
struct ExtensionResponse {
  Feature feature = Feature::kStream;
  uint64_t id = 0;
  ProviderResult result = ProviderResult::kFailed;
  uint64_t completed_us = 0;
  std::string payload;
};
bool PackExtensionReply(const ExtensionResponse& response, std::string* payload);
bool UnpackExtensionReply(const std::string& payload, ExtensionResponse* response);
bool ParseUnsigned(const std::string& text, uint64_t* value);
bool ParseSigned(const std::string& text, int64_t* value);

// The reply registry owns completions until an authenticated matching reply
// takes them, or shutdown explicitly cancels them. Invalid replies cannot erase
// the callback that protocol-failure teardown still owes its caller.
class ExtensionReplies {
 public:
  struct Pending {
    Owner owner;
    Feature feature = Feature::kStream;
    ExtensionCompletion completion;
    bool view_scoped = false;  // IsViewScopedCall
  };
  enum class Match { kUnknown, kInvalid, kReady };
  bool Add(uint64_t id, Pending pending);
  Match Take(uint64_t id, Owner owner, Feature feature, Pending* pending);
  void Cancel();
 private:
  std::map<uint64_t, Pending> pending_;
};
// The result the app-side caller receives for a matched reply. A
// document-scoped call needs its exact owner still current (else kCancelled,
// unless the native side already retired it); a view-scoped call only needs
// its view still live.
ProviderResult SettleExtensionReply(const ExtensionReplies::Pending& pending,
                                    ProviderResult result, bool owner_current,
                                    bool view_live);
}  // namespace alloy::guest
#endif
