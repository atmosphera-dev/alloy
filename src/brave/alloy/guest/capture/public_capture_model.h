// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_PUBLIC_CAPTURE_MODEL_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_PUBLIC_CAPTURE_MODEL_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "base/containers/span.h"
#include "base/functional/callback.h"
#include "base/synchronization/lock.h"
#include "base/thread_annotations.h"
#include "brave/alloy/guest/capture/camera_catalog.h"
#include "brave/alloy/guest/capture/capture_outcomes.h"
#include "brave/alloy/guest/capture/device_consent.h"
#include "brave/alloy/guest/capture/display_broker.h"
#include "brave/alloy/guest/capture/guest_capture_client.h"
#include "brave/alloy/guest/capture/microphone_broker.h"

// The rules behind the public capture objects (alloy_capture.h), kept free of
// CEF reference counting so each is a named, unit-tested function. The
// public objects hold these values and call these rules.
namespace alloy::capture {

// A device the app builds with AlloyCreateCaptureDevice (v3 section 2,
// row 3): the microphone's one channel count or the camera's formats.
struct PublicDevice {
  uint32_t kind = 0;  // kCaptureKindMicrophone or kCaptureKindCamera.
  std::string id;
  std::string label;
  std::string group_id;
  std::optional<int> channels;
  std::vector<VideoStreamFormat> formats;
};

// Null for another kind or an empty ID.
std::optional<PublicDevice> MakePublicDevice(uint32_t kind,
                                             std::string id,
                                             std::string label,
                                             std::string group_id);
// A microphone takes one format: 48000 Hz with 1 or 2 channels (decision
// (f): one channel count per microphone). False otherwise, changing nothing.
bool AddPublicAudioFormat(PublicDevice& device, int sample_rate, int channels);
// A camera takes any number of valid formats (IsValidVideoStreamFormat).
bool AddPublicVideoFormat(PublicDevice& device, VideoStreamFormat format);

// SetDevices (v3 section 2, row 4): the whole list for one kind, or nullopt
// (nothing changes) for another kind's device, a microphone without its
// format, duplicate or empty IDs, or invalid formats. A microphone's group ID
// isn't reported to the page (decision (f)).
std::optional<std::vector<MicrophoneDevice>> ToMicrophoneCatalog(
    base::span<const PublicDevice> devices);
std::optional<std::vector<CameraCatalogEntry>> ToCameraCatalog(
    base::span<const PublicDevice> devices);

// The app's answer under construction (AlloyCreateCaptureSelection).
struct PublicSelection {
  DeviceSelection devices;
  std::optional<DisplaySelection> display;
};
// SelectDevice: a microphone or camera kind and a non-empty ID.
bool SelectPublicDevice(PublicSelection& selection,
                        uint32_t kind,
                        std::string device_id);
// SelectDisplay: a non-empty source ID.
bool SelectPublicDisplay(PublicSelection& selection, DisplaySelection display);

// GetKindsMask of a device request: the kinds it asks the app for.
uint32_t DeviceRequestKinds(const DeviceRequestInfo& info);
// GetKindsMask of a display request: video, and audio when the page asked.
uint32_t DisplayRequestKinds(const DisplayRequestInfo& info);
// GetRequestedDeviceIds(kind) of a device request; empty for other kinds.
const std::vector<std::string>& RequestedDeviceIds(const DeviceRequestInfo& info,
                                                   uint32_t kind);
// IsExact(): true when any asked kind's deviceId is exact (provisional,
// phase2b-question-is-exact.md, option A).
bool IsExactDeviceRequest(const DeviceRequestInfo& info);

// One binding's final OnUnbound (v3 section 1, row 4): it runs once, after
// every bound kind unbound and once its reason is known. The reason is
// UNBOUND after the app's Unbind(), else the view's ending (VIEW_CLOSED or
// DISCONNECTED), whichever was learnt first.
class UnboundGate {
 public:
  explicit UnboundGate(uint32_t bound_kinds);
  // The app called Unbind().
  void AppUnbound();
  // The view ended with |reason|.
  void ViewEnded(CaptureEndReason reason);
  // One kind's internal OnUnbound.
  void KindUnbound(uint32_t kind);
  // The reason to report now, once: nullopt until every bound kind unbound
  // and the reason is known, and after it was taken.
  std::optional<CaptureEndReason> Take();

 private:
  uint32_t pending_kinds_;
  std::optional<CaptureEndReason> reason_;
  bool taken_ = false;
};

// The regular views bound to a provider (v3 section 2, row 1): a binder
// claims the view's browser ID synchronously, from any thread, and the
// binding releases it after its OnUnbound, so the view can be bound again.
class CaptureBindingRegistry {
 public:
  CaptureBindingRegistry();
  ~CaptureBindingRegistry();
  // False when |view| is already bound.
  bool Claim(int view);
  void Release(int view);

 private:
  base::Lock lock_;
  std::set<int> bound_ GUARDED_BY(lock_);
};

// A guest binding's operations on its feed, on the binding's sequence. The
// feed arrives once the guest accepted the binding: operations queued before
// run then, in order; after a failed bind (no feed) they are dropped, as are
// later ones.
class GuestFeedQueue {
 public:
  using Operation = base::OnceCallback<void(GuestCaptureFeed&)>;
  GuestFeedQueue();
  ~GuestFeedQueue();
  void Run(Operation operation);
  // Once: the bound feed, or null when the bind failed.
  void Ready(std::shared_ptr<GuestCaptureFeed> feed);

 private:
  bool ready_ = false;
  std::shared_ptr<GuestCaptureFeed> feed_;
  std::vector<Operation> queued_;
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_PUBLIC_CAPTURE_MODEL_H_
