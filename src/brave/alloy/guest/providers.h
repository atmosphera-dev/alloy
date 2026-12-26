// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_PROVIDERS_H_
#define BRAVE_ALLOY_GUEST_PROVIDERS_H_
#include <functional>
#include <array>
#include <string_view>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include "base/files/scoped_file.h"
#include "brave/alloy/guest/protocol/session.h"

namespace alloy::guest {
enum class Feature { kLinuxLock, kStream, kMedia, kIntegration,
                     kAccessibility, kNamespaceLock, kCapture, kGuard, kStatus,
                     kDevTools, kCertificates };
inline constexpr std::array<std::string_view, 11> kFeatureNames = {
    "linux_lock", "stream", "media", "integration", "accessibility",
    "namespace_lock", "capture", "guard", "status", "devtools", "certificates"};
inline constexpr uint64_t kKnownFeatures = (uint64_t{1} << kFeatureNames.size()) - 1;
// PREPARED-only capability; it does not own an extension provider.
inline constexpr uint64_t kGpuPicturesCapability = uint64_t{1} << 63;
enum class ProviderResult { kOk, kUnavailable, kCancelled, kFailed, kRetired };
class ProviderReply {
 public:
  ProviderReply() = default;
  template <typename Callback>
    requires (!std::is_same_v<std::remove_cvref_t<Callback>, ProviderReply> &&
              std::is_invocable_r_v<void, Callback&, ProviderResult, std::string>)
  ProviderReply(Callback&& callback) : callback_(std::forward<Callback>(callback)) {}
  explicit operator bool() const { return !!callback_; }
  void operator()(ProviderResult result, std::string value) const {
    callback_(result, std::move(value));
  }

 private:
  friend class Providers;
  friend class ViewReferee;
  void MarkReceiptAdmitted() const {
    if (receipt_admitted_) receipt_admitted_();
  }
  std::function<void(ProviderResult, std::string)> callback_;
  std::function<void()> receipt_admitted_;
};
using ProviderCall = std::function<void(const Owner&, const std::string&,
                                       const std::string&, ProviderReply)>;
using DeliveryCheck = std::function<bool()>;

// No default native implementation. Each leaf owner injects its own operations
// without importing the session consumer. The control owner retains identity,
// cancellation and exactly-once completion independently of resource transport.
struct Provider {
  ProviderCall call;
  // Reserved @release only retires resources owned by the exact original
  // owner/token. It cannot admit content work and does not require a still-live
  // document: leases may outlive navigation/resize. Every leaf validates tokens.
  ProviderCall release = {};
  // A synchronous call must consume its delivery check on the owner sequence
  // before acting. It must not retain the check or its borrowed resources.
  std::function<void(const Owner&, const std::string&, const std::string&,
                     ProviderReply, DeliveryCheck)> guarded_call = {};
  // An FD received on the resource lane and paired by the session with this
  // control call. The provider still validates the resource's own authority.
  std::function<void(const Owner&, const std::string&, const std::string&,
                     ProviderReply, base::ScopedFD)> resource_call = {};
  bool available() const { return !!call; }
};
Provider LinuxLockProvider(ProviderCall call = {});
Provider StreamProvider(ProviderCall call = {});
Provider MediaProvider(ProviderCall call = {});
Provider IntegrationProvider(ProviderCall call = {});
Provider AccessibilityProvider(ProviderCall call = {});
Provider NamespaceLockProvider(ProviderCall call = {});
Provider CaptureProvider(ProviderCall call = {});
Provider DevToolsProvider(ProviderCall call = {});

class Providers {
 public:
  using Owns = std::function<bool(const Owner&)>;
  // The view's owner of now, or nothing when the view no longer exists.
  using Current = std::function<std::optional<Owner>(uint64_t view)>;
  // Post must schedule onto the owning session sequence from any thread.
  using Post = std::function<void(std::function<void()>)>;
  Providers(Owns owns, Current current, Post post);
  ~Providers();
  Providers(const Providers&) = delete;
  Providers& operator=(const Providers&) = delete;
  // Install before admission, on the session sequence. A provider is never
  // installed automatically as a response to a failed/missing implementation.
  bool Install(Feature feature, Provider provider);
  void Admit();
  bool Available(Feature feature) const;
  // A provider gets the setup of an endpoint (IsEndpointSetup) with the view's
  // owner of now, whatever document the app knew when it sent the call. Every
  // other call keeps the owner it was sent with.
  void Invoke(Feature feature, Owner owner, const std::string& operation,
               const std::string& payload, ProviderReply reply,
               DeliveryCheck check = {}, base::ScopedFD resource = {});
  // A navigation or stream restart replaced |owner|: its document-scoped
  // calls end. The view's binding-level calls (IsViewScopedCall) continue.
  void Cancel(const Owner& owner);
  // The view retires: every call of |view| ends, binding-level ones included.
  void CancelView(uint64_t view);
  void Close();
 private:
  struct Pending;
  struct Lifetime;
  void CancelMatching(const std::function<bool(const Pending&)>& matches);
  Owns owns_;
  Current current_;
  Post post_;
  bool admitted_ = false;
  bool closed_ = false;
  std::map<Feature, Provider> providers_;
  std::map<uint64_t, std::shared_ptr<Pending>> pending_;
  uint64_t next_pending_ = 1;
  std::shared_ptr<Lifetime> lifetime_;
};
}  // namespace alloy::guest
#endif
