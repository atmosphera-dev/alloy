// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/session/client.h"
#include "brave/alloy/status/capabilities.h"
#include "brave/alloy/guest/media/gpu_types.h"

#include "base/alloy/buildflags.h"
#include "brave/alloy/guest/capture/guest_capture_client.h"
#if BUILDFLAG(ALLOY_ENABLE_DIAGNOSTIC_LOGGING)
#include "brave/alloy/guest/media/diagnostics.h"
#include <cstdio>
#include <string_view>
#endif

#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <deque>
#include <fcntl.h>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <poll.h>
#include <set>
#include <sys/eventfd.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>

#include "brave/alloy/guest/build_identity.h"
#include "brave/alloy/guest/certificates/certificate_client.h"
#include "brave/alloy/guest/capture/guest_microphone_control.h"
#include "brave/alloy/guest/linux_lock/protection.h"
#include "brave/alloy/guest/providers.h"
#include "brave/alloy/guest/session/supervisor.h"
#include "brave/alloy/guest/session/event_scope.h"
#include "brave/alloy/guest/session/extensions.h"
#include "cef/libcef/browser/alloy/alloy_status_impl.h"
#include "brave/alloy/guest/session/view_referee.h"
#include "brave/alloy/guest/stream/stream_client.h"
#include "brave/alloy/guest/integration/integration_client.h"
#include "brave/alloy/guest/accessibility/accessibility_client.h"
#include "brave/alloy/guest/devtools/devtools_client.h"
#include "brave/alloy/guest/media/media_client.h"
#include "brave/alloy/thread_name.h"
#include "cef/include/cef_api_hash.h"
#include "cef/include/cef_version.h"
#include "cef/libcef/browser/alloy/alloy_guard_impl.h"
#include "cef/libcef/common/api_version_util.h"
#include "cef/libcef/common/net/url_util.h"
#include "net/base/net_errors.h"
#include "url/gurl.h"

namespace alloy::guest {
bool ParseProtection(const std::string& value, Protection* protection) {
  for (auto item : {Protection::kUnavailable, Protection::kNamedWritersOnly,
                    Protection::kDataWritesDenied, Protection::kReadOnlyView}) {
    if (ProtectionName(item) == value) {
      *protection = item;
      return true;
    }
  }
  return false;
}

std::string ProtectionName(Protection protection) {
  switch (protection) {
    case Protection::kUnavailable: return "unavailable";
    case Protection::kNamedWritersOnly: return "named-writers-only";
    case Protection::kDataWritesDenied: return "data-writes-denied";
    case Protection::kReadOnlyView: return "read-only-view";
  }
  return {};
}

bool ValidateSettings(const Settings& settings) {
  return (settings.mode == "memory" || settings.mode == "stateless") &&
         (settings.network == "keep" ||
          (settings.mode == "stateless" && settings.network == "cut")) &&
         !ProtectionName(settings.required).empty() &&
         (!settings.developmental || settings.required == Protection::kUnavailable) &&
         settings.data_directory.find('\0') == std::string::npos &&
         (settings.data_directory.empty() || settings.data_directory[0] == '/') &&
         (settings.gpu_adapter.empty()
             ? !settings.gpu_frames
             : media::GpuAdapterPath(settings.gpu_adapter));
}

std::string BuildIdentity() {
  return std::string(CEF_VERSION) + ":" + ALLOY_GUEST_BUILD_ID;
}
std::string ApiIdentity() {
  const char* hash = cef_api_hash(CEF_API_VERSION, 0);
  return hash ? hash : "";
}

namespace {
#if BUILDFLAG(ALLOY_ENABLE_DIAGNOSTIC_LOGGING)
bool MediaDiagnosticsRequested() {
  const char* opt_in = std::getenv(media::kDiagnosticOptIn);
  return opt_in && std::string_view(opt_in) == "1";
}

void WriteMediaDiagnostic(const std::string& json) {
  const auto line = std::string(media::kDiagnosticLinePrefix) + json + '\n';
  // Same stdio owner as the reference app's whole-line events. Chromium and
  // the guest never get access to the app's output descriptor.
  std::fputs(line.c_str(), stdout);
  std::fflush(stdout);
}
#endif

class SettingsImpl final : public AlloyGuestSettings {
 public:
  explicit SettingsImpl(Settings settings) : settings_(std::move(settings)) {}
  CefString GetStorageMode() override { return settings_.mode; }
  CefString GetNetworkState() override { return settings_.network; }
  CefString GetRequiredProtection() override { return ProtectionName(settings_.required); }
  bool AllowsDevelopmentalUnavailable() override { return settings_.developmental; }
  CefString GetReadOnlyDataDirectory() override { return settings_.data_directory; }
  CefString GetGpuAdapter() override { return settings_.gpu_adapter; }
  CefString GetGpuDisplay() override { return {}; }
  bool UsesGpuFrames() override { return settings_.gpu_frames; }
 private:
  const Settings settings_;
  IMPLEMENT_REFCOUNTING(SettingsImpl);
};

class ProtectionImpl final : public AlloyGuestProtection {
 public:
  explicit ProtectionImpl(std::vector<std::string> fields)
      : fields_(std::move(fields)) {}
  CefString GetFilesystem() override { return fields_[0]; }
  CefString GetProcessCoverage() override { return fields_[1]; }
  CefString GetScratchBacking() override { return fields_[2]; }
  CefString GetSandbox() override { return fields_[3]; }
  CefString GetLimits() override { return fields_[4]; }
 private:
  const std::vector<std::string> fields_;
  IMPLEMENT_REFCOUNTING(ProtectionImpl);
};

class CapabilitiesImpl final : public AlloyGuestCapabilities {
 public:
  explicit CapabilitiesImpl(uint64_t features) : features_(features) {}
  bool IsAvailable(const CefString& feature) override {
    auto name = feature.ToString();
    if (name == "gpu_pictures") return (features_ & kGpuPicturesCapability) != 0;
    for (size_t index = 0; index < kFeatureNames.size(); ++index)
      if (name == kFeatureNames[index])
        return (features_ & (uint64_t{1} << index)) != 0;
    return false;
  }
 private:
  const uint64_t features_;
  IMPLEMENT_REFCOUNTING(CapabilitiesImpl);
};

class ViewImpl;
struct Command {
  Message kind = Message::kClose;
  uint64_t view = 0;
  uint64_t request = 0;
  int width = 0;
  int height = 0;
  std::string payload;
  CefRefPtr<AlloyGuestViewHandler> handler;
  Feature feature = Feature::kStream;
  std::string operation;
  ExtensionCompletion completion;
  std::optional<Owner> original_owner;
  std::shared_ptr<const base::ScopedFD> revocation;
  std::shared_ptr<const base::ScopedFD> view_guard;
  base::ScopedFD capture_resource;
};

bool Revoked(const std::shared_ptr<const base::ScopedFD>& revocation) {
  if (!revocation) return false;
  pollfd check{revocation->get(), POLLIN, 0};
  int ready;
  do { ready = poll(&check, 1, 0); } while (ready < 0 && errno == EINTR);
  return ready != 0;
}

struct ClientCore : public std::enable_shared_from_this<ClientCore> {
  enum class Admission { kStarting, kReady, kAdmitted, kCancelled };
  explicit ClientCore(int wake) : wake(wake) {}
  ~ClientCore() { close(wake); }
  bool Enqueue(Command command, const std::string& required_state) {
    std::lock_guard guard(mutex);
    if (closing || state != required_state ||
        (command.kind == Message::kExtensionCall && closing_views.contains(command.view) &&
         command.operation != "@release"))
      return false;
    if (IsViewWork(command.feature, command.operation)) {
      auto referee = referees.find(command.view);
      if (referee == referees.end() || !(command.view_guard = referee->second->InputGuard()))
        return false;
    }
    commands.push_back(std::move(command));
    WakeCallback()();
    return true;
  }
  bool EnqueueGuard(std::string operation,
                    std::string payload,
                    ExtensionCompletion completion = {}) {
    return EnqueueExtension(Feature::kGuard, 0, std::move(operation),
                            std::move(payload), std::move(completion));
  }
  bool EnqueueExtension(Feature feature, uint64_t view,
                        std::string operation, std::string payload,
                        ExtensionCompletion completion) {
    if (!(features & (uint64_t{1} << static_cast<unsigned>(feature))) ||
        !FitsExtensionEnvelope(feature, operation, payload)) {
      return false;
    }
    Command command;
    command.kind = Message::kExtensionCall;
    command.feature = feature;
    command.view = view;
    command.operation = std::move(operation);
    command.payload = std::move(payload);
    command.completion = std::move(completion);
    return Enqueue(std::move(command), "ACTIVE");
  }
  bool ObserveGuard(CefRefPtr<AlloyBlockEventObserver> observer) {
    CefRefPtr<AlloyBlockEventObserver> previous;
    {
      std::lock_guard guard(mutex);
      if (closing || state != "ACTIVE" ||
          !(features & (1u << static_cast<unsigned>(Feature::kGuard))) ||
          guard_subscription == std::numeric_limits<uint64_t>::max()) {
        return false;
      }
      ++guard_subscription;
      Command command;
      command.kind = Message::kExtensionCall;
      command.feature = Feature::kGuard;
      command.operation = kObserveGuardEvents;
      command.payload = std::to_string(observer ? guard_subscription : 0);
      previous = std::exchange(guard_observer, std::move(observer));
      commands.push_back(std::move(command));
      WakeCallback()();
    }
    return true;
  }
  CefRefPtr<AlloyBlockEventObserver> GuardObserver(uint64_t subscription) {
    std::lock_guard guard(mutex);
    return !closing && state == "ACTIVE" && subscription == guard_subscription
               ? guard_observer
               : nullptr;
  }
  void ReleaseGuardObserver() {
    CefRefPtr<AlloyBlockEventObserver> previous;
    {
      std::lock_guard guard(mutex);
      previous = std::move(guard_observer);
    }
  }
  bool ObserveReadiness(CefRefPtr<AlloyDataReadinessObserver> observer) {
    CefRefPtr<AlloyDataReadinessObserver> previous;
    {
      std::lock_guard guard(mutex);
      if (closing || state != "ACTIVE" ||
          !(features & (uint64_t{1} << static_cast<unsigned>(Feature::kStatus))))
        return false;
      const auto subscription = readiness_subscription.Replace(!!observer);
      if (!subscription)
        return false;
      Command command;
      command.kind = Message::kExtensionCall;
      command.feature = Feature::kStatus;
      command.operation = kObserveStatusReadiness;
      command.payload = std::to_string(*subscription);
      previous = std::exchange(readiness_observer, std::move(observer));
      commands.push_back(std::move(command));
      WakeCallback()();
    }
    return true;
  }
  CefRefPtr<AlloyDataReadinessObserver> ReadinessObserver(uint64_t subscription) {
    std::lock_guard guard(mutex);
    return !closing && state == "ACTIVE" && readiness_subscription.Matches(subscription)
               ? readiness_observer
               : nullptr;
  }
  void ReleaseReadinessObserver() {
    CefRefPtr<AlloyDataReadinessObserver> previous;
    {
      std::lock_guard guard(mutex);
      readiness_subscription.Retire();
      previous = std::move(readiness_observer);
    }
  }
  uint64_t EnqueueNavigation(Command command, const std::atomic<bool>& retired) {
    std::lock_guard guard(mutex);
    if (closing || retired || state != "ACTIVE") return 0;
    auto& requests = navigations[command.view];
    if (!IsAppNavigation(requests.next)) return 0;
    const auto request = requests.next++;
    requests.pending.emplace(request, 0);
    command.request = request;
    commands.push_back(std::move(command));
    WakeCallback()();
    return request;
  }
  void ObserveNavigation(const Owner& owner) {
    std::lock_guard guard(mutex);
    auto view = navigations.find(owner.view);
    if (view == navigations.end()) return;
    auto request = view->second.pending.find(owner.request);
    if (request != view->second.pending.end()) request->second = owner.document;
  }
  bool TakeNavigation(const Owner& owner, bool same_document) {
    std::lock_guard guard(mutex);
    auto view = navigations.find(owner.view);
    if (view == navigations.end()) return false;
    auto request = view->second.pending.find(owner.request);
    if (request == view->second.pending.end() ||
        (request->second != owner.document && !(same_document && !request->second)))
      return false;
    view->second.pending.erase(request);
    return true;
  }
  std::map<uint64_t, uint64_t> RetireNavigations(uint64_t view) {
    std::lock_guard guard(mutex);
    auto found = navigations.extract(view);
    if (found.empty()) return {};
    return std::move(found.mapped().pending);
  }
  void Close() {
    std::lock_guard guard(mutex);
    if (closing)
      return;
    closing = true;
    state = "CLOSING";
    RevokeViewInputLocked();
    // No browser was admitted yet: cancellation must also reach a stopped init
    // or probe, rather than depending on either process servicing socket EOF.
    if (admission != Admission::kAdmitted) ForceCustodyLocked();
    else if (custody) custody->RequestClose(WakeCallback());
    else WakeCallback()();
  }
  void Terminate() {
    std::lock_guard guard(mutex);
    if (state == "CLOSED" || terminated)
      return;
    terminated = true;
    closing = true;
    state = "CLOSING";
    RevokeViewInputLocked();
    // The custody owner disconnects and forces independently of callbacks.
    ForceCustodyLocked();
  }
  std::function<void()> WakeCallback() const {
    return [fd = wake] {
      uint64_t one = 1;
      ssize_t result;
      do { result = write(fd, &one, sizeof(one)); } while (result < 0 && errno == EINTR);
    };
  }
  void RevokeViewInputLocked() {
    for (const auto& [id, referee] : referees) referee->RevokeInputGate();
  }
  void ForceCustodyLocked() {
    bool pending = admission != Admission::kAdmitted;
    admission = Admission::kCancelled;
    if (custody) {
      custody->RequestForce(pending, WakeCallback());
    } else WakeCallback()();
  }
  CustodyInstall InstallCustody(Supervisor* value) {
    std::lock_guard guard(mutex);
    if (closing) return CustodyInstall::kCancelled;
    SupervisorForkLock fork_guard;
    value->mirror_status = fcntl(value->status_channel, F_DUPFD_CLOEXEC, 3);
    if (value->mirror_status < 0) {
      if (value->mirror_status >= 0) close(value->mirror_status);
      value->mirror_status = -1;
      custody_error = true;
      return CustodyInstall::kFailed;
    }
    custody = value;
    return CustodyInstall::kInstalled;
  }
  bool Admit() {
    std::lock_guard guard(mutex);
    // READY, grant, Close and Terminate have exactly one admission commit.
    if (closing || !custody || admission != Admission::kStarting) return false;
    admission = Admission::kReady;
    if (!AdmitSupervisor(custody->mirror_status)) return false;
    admission = Admission::kAdmitted;
    return true;
  }
  bool ReleaseCustody() {
    std::lock_guard guard(mutex);
    SupervisorForkLock fork_guard;
    if (custody) {
      if (custody->mirror_status >= 0 && close(custody->mirror_status)) custody_error = true;
      custody->mirror_status = -1;
    }
    custody = nullptr;
    return !custody_error;
  }
  bool IsTerminated() {
    std::lock_guard guard(mutex);
    return terminated;
  }
  std::string GetState() {
    std::lock_guard guard(mutex);
    return state;
  }
  bool IsClosing() {
    std::lock_guard guard(mutex);
    return closing;
  }
  bool SetState(const std::string& value) {
    std::lock_guard guard(mutex);
    if (!closing || value == "CLOSING" || value == "CLOSED" || value == "FAILED") {
      state = value;
      return true;
    }
    return false;
  }
  std::deque<Command> TakeCommands() {
    std::lock_guard guard(mutex);
    std::deque<Command> result;
    result.swap(commands);
    return result;
  }
  struct NavigationRequests {
    uint64_t next = 1;
    std::map<uint64_t, uint64_t> pending;  // request -> document (0 before start)
  };
  ExtensionEndpoint Endpoint(uint64_t view) {
    std::weak_ptr<ClientCore> weak = shared_from_this();
    return {
      [weak, view](Feature feature, std::string operation, std::string payload,
                   ExtensionCompletion completion) {
        auto core = weak.lock();
        if (!core) return false;
        Command command;
        command.kind = Message::kExtensionCall;
        command.view = view; command.feature = feature;
        command.operation = std::move(operation);
        command.payload = std::move(payload);
        command.completion = std::move(completion);
        return core->Enqueue(std::move(command), "ACTIVE");
      },
      [weak, view](Feature feature, std::shared_ptr<ExtensionSink> sink) {
        auto core = weak.lock();
        if (!core) return false;
        Owner owner;
        {
          std::lock_guard guard(core->mutex);
          auto found = core->extension_owners.find(view);
          if (core->closing || found == core->extension_owners.end() ||
              core->closing_views.contains(view) ||
              !AttachExtensionSink(core->sinks, view, feature, sink)) return false;
          owner = found->second;
        }
        sink->OwnerChanged(owner);
        return true;
      },
      [weak, view](Feature feature, Owner original, std::string payload) {
        auto core = weak.lock();
        if (!core || original.view != view) return false;
        Command command;
        command.kind = Message::kExtensionCall;
        command.view = view; command.feature = feature;
        command.operation = "@release"; command.original_owner = original;
        command.payload = std::move(payload);
        return core->Enqueue(std::move(command), "ACTIVE");
      },
      [weak, view](Feature feature, Owner original, std::string operation,
                   std::string payload, ExtensionCompletion completion) {
        auto core = weak.lock();
        if (!core || original.view != view) return false;
        Command command;
        command.kind = Message::kExtensionCall;
        command.view = view; command.feature = feature;
        command.operation = std::move(operation); command.original_owner = original;
        command.payload = std::move(payload); command.completion = std::move(completion);
        return core->Enqueue(std::move(command), "ACTIVE");
      },
      [weak, view](Feature feature, Owner original, std::string operation, stream::InteractionData input) {
        auto core = weak.lock();
        return core ? core->Interact(view, feature, original, std::move(operation), std::move(input)) : 0;
      },
      [weak](Feature feature, std::function<std::shared_ptr<ExtensionClientState>()> create) {
        auto core = weak.lock();
        if (!core) return std::shared_ptr<ExtensionClientState>();
        std::lock_guard guard(core->mutex);
        auto& state = core->client_states[feature];
        if (!state && !core->closing) state = create();
        return state;
      },
      [weak, view](Feature feature, Owner original, std::string operation, stream::InteractionData input,
                   std::shared_ptr<const base::ScopedFD> revocation) {
        auto core = weak.lock();
        return core ? core->Interact(view, feature, original, std::move(operation), std::move(input),
                                     std::move(revocation)) : 0;
      },
      [weak, view] {
        auto core = weak.lock();
        if (!core) return std::shared_ptr<ViewReferee>();
        std::lock_guard guard(core->mutex);
        auto found = core->referees.find(view);
        return found == core->referees.end() ? nullptr : found->second;
      },
      [weak, view](std::string operation, std::string payload,
                   base::ScopedFD resource, ExtensionCompletion completion) {
        auto core = weak.lock();
        if (!core || !resource.is_valid() ||
            !IsCaptureResource(Feature::kCapture, operation)) return false;
        Command command;
        command.kind = Message::kExtensionCall;
        command.view = view;
        command.feature = Feature::kCapture;
        command.operation = std::move(operation);
        command.payload = std::move(payload);
        command.completion = std::move(completion);
        command.capture_resource = std::move(resource);
        return core->Enqueue(std::move(command), "ACTIVE");
      },
      [weak, view](Feature feature, const ExtensionSink* sink) {
        auto core = weak.lock();
        if (!core) return;
        std::lock_guard guard(core->mutex);
        DetachExtensionSink(core->sinks, view, feature, sink);
      }
    };
  }
  uint64_t Interact(uint64_t view, Feature feature, Owner original,
                     std::string operation, stream::InteractionData input,
                     std::shared_ptr<const base::ScopedFD> revocation = {}) {
    std::lock_guard guard(mutex);
    auto referee = referees.find(view);
    auto next = referee == referees.end() ? std::nullopt : referee->second->NextInteraction();
    if (closing || state != "ACTIVE" || original.view != view || closing_views.contains(view) ||
        !extension_owners.contains(view) || !next ||
        (operation != kGuardedPublicationOperation && Revoked(revocation))) return 0;
    Command command;
    if (IsViewWork(feature, operation) && !(command.view_guard = referee->second->InputGuard()))
      return 0;
    input.id = *next;
    std::string payload, envelope;
    if (!stream::FitsInteraction(input) || !stream::PackInteraction(input, &payload) ||
        !PackExtension({feature, std::numeric_limits<uint64_t>::max(), operation, payload}, &envelope)) return 0;
    command.kind = Message::kExtensionCall;
    command.view = view; command.feature = feature; command.operation = std::move(operation);
    command.payload = std::move(payload); command.original_owner = original;
    command.revocation = std::move(revocation);
    std::weak_ptr<ClientCore> weak = shared_from_this();
    command.completion = [weak, view, id = input.id](ProviderResult result, uint64_t time, std::string) {
      if (auto core = weak.lock()) core->FinishInteraction(view, id, result, time);
    };
    if (!referee->second->AdmitInteraction(feature, original, input,
        [weak](ViewReferee::Action action) {
          if (auto core = weak.lock()) core->DeliverInteraction(std::move(action));
        })) return 0;
    commands.push_back(std::move(command));
    uint64_t one = 1; ssize_t result;
    do { result = write(wake, &one, sizeof(one)); } while (result < 0 && errno == EINTR);
    return input.id;
  }
  bool ReceiveInteraction(Feature feature, Owner original, const std::string& payload) {
    stream::InteractionData value;
    if (!stream::UnpackInteraction(payload, &value) || value.outcome.empty()) return false;
    std::shared_ptr<ViewReferee> referee;
    {
      std::lock_guard guard(mutex);
      auto found = referees.find(original.view);
      if (found == referees.end()) return true;
      referee = found->second;
    }
    return referee->ResolveInteraction(feature, original, value) != ViewReferee::Receipt::kInvalid;
  }
  void DeliverInteraction(ViewReferee::Action action) {
    std::shared_ptr<ExtensionSink> sink;
    {
      std::lock_guard guard(mutex);
      if (auto receiver = sinks.find({action.owner.view, Feature::kStream}); receiver != sinks.end())
        sink = receiver->second;
    }
    std::string payload;
    if (sink && stream::PackInteraction(action.input, &payload))
      sink->Event(action.owner, stream::kInteractionOperation, std::move(payload));
  }
  void FinishInteraction(uint64_t view, uint64_t id, ProviderResult result, uint64_t time) {
    std::shared_ptr<ViewReferee> referee;
    std::optional<Owner> current;
    {
      std::lock_guard guard(mutex);
      auto found = referees.find(view);
      if (found == referees.end() || (closing && result == ProviderResult::kCancelled)) return;
      referee = found->second;
      if (auto owner = extension_owners.find(view); owner != extension_owners.end())
        current = owner->second;
    }
    referee->CompleteInteraction(id, result, time, current);
  }
  bool PublishExtensionOwner(Owner owner) {
    std::lock_guard guard(mutex);
    if (closing || referees.contains(owner.view)) return false;
    auto referee = std::make_shared<ViewReferee>(owner.view);
    if (!referee->OpenInputGate()) return false;
    referees.emplace(owner.view, std::move(referee));
    extension_owners.emplace(owner.view, owner);
    return true;
  }
  void ExtensionOwner(Owner owner) {
    std::vector<std::shared_ptr<ExtensionSink>> notify;
    {
      std::lock_guard guard(mutex);
      if (!extension_owners.contains(owner.view) || closing_views.contains(owner.view)) {
        return;  // A received generation never reopens an app-retired view.
      }
      extension_owners[owner.view] = owner;
      for (const auto& [key, sink] : sinks)
        if (key.first == owner.view) notify.push_back(sink);
    }
    for (const auto& sink : notify) sink->OwnerChanged(owner);
  }
  std::shared_ptr<ExtensionSink> Sink(uint64_t view, Feature feature) {
    std::lock_guard guard(mutex);
    auto found = sinks.find({view, feature});
    return found == sinks.end() ? nullptr : found->second;
  }
  void RetireExtensions(uint64_t view, bool draining = false, bool native_closed = false,
                        ViewEnd end = ViewEnd::kClosed) {
    std::shared_ptr<ViewReferee> referee;
    {
      std::lock_guard guard(mutex);
      if (!extension_owners.contains(view)) return;
      if (!closing_views.insert(view).second && draining) return;
      auto found = referees.find(view);
      if (found != referees.end()) {
        referee = found->second;
        referee->RevokeInputGate();
      }
    }
    // Keep the original receiver published until all referee effects have
    // enqueued their receipts, including when a receipt requests close.
    auto retire = [self = shared_from_this(), view, draining, end] {
      self->RetireExtensionSinks(view, draining, end);
    };
    if (!referee) { retire(); return; }
    if (draining) {
      referee->Boundary([referee, retire = std::move(retire)] {
        referee->BeginClose(true);
        retire();
      });
    } else {
      referee->EndDrain(native_closed, std::move(retire));
    }
  }
  void RetireExtensionSinks(uint64_t view, bool draining, ViewEnd end) {
    std::vector<std::shared_ptr<ExtensionSink>> retire;
    std::shared_ptr<ExtensionSink> stream_sink;
    {
      std::lock_guard guard(mutex);
      if (!draining) {
        closing_views.erase(view);
        extension_owners.erase(view);
        referees.erase(view);
      }
      for (auto it = sinks.begin(); it != sinks.end();) {
        if (it->first.first == view) {
          if (it->first.second == Feature::kStream) {
            stream_sink = it->second;
            if (draining) { ++it; continue; }
          }
          retire.push_back(it->second);
          retired_sinks.push_back(it->second);
          it = sinks.erase(it);
        } else { ++it; }
      }
    }
    if (stream_sink && draining) stream_sink->Revoke();
    for (const auto& sink : retire) sink->ViewEnded(end);
  }
  void WaitExtensions() {
    std::vector<std::shared_ptr<ExtensionSink>> retired;
    { std::lock_guard guard(mutex); retired.swap(retired_sinks); }
    for (const auto& sink : retired) sink->Wait();
  }
  const int wake;
  // The PREPARED capabilities (kFeatureNames bits), for the capture binder.
  std::atomic<uint64_t> features{0};
  std::set<uint64_t> closing_views;
  std::mutex mutex;
  std::string state = "STARTING";
  bool closing = false;
  bool terminated = false;
  Supervisor* custody = nullptr;
  Admission admission = Admission::kStarting;
  bool custody_error = false;
  std::deque<Command> commands;
  uint64_t guard_subscription = 0;
  CefRefPtr<AlloyBlockEventObserver> guard_observer;
  StatusSubscription readiness_subscription;
  CefRefPtr<AlloyDataReadinessObserver> readiness_observer;
  std::map<uint64_t, NavigationRequests> navigations;
  std::map<uint64_t, Owner> extension_owners;
  ExtensionSinks sinks;
  std::vector<std::shared_ptr<ExtensionSink>> retired_sinks;
  std::map<Feature, std::shared_ptr<ExtensionClientState>> client_states;
  std::map<uint64_t, std::shared_ptr<ViewReferee>> referees;
};

class ViewImpl final : public AlloyGuestView {
 public:
  ViewImpl(uint64_t id, std::weak_ptr<ClientCore> client)
      : id_(id), client_(std::move(client)) {}
  uint64_t GetId() override { return id_; }
  // v3 section 2, row 1: only a session that reported "capture" binds.
  bool BindCapture(scoped_refptr<base::SequencedTaskRunner> runner,
                   capture::GuestCaptureProviders providers,
                   capture::GuestCaptureReady ready) {
    auto client = client_.lock();
    const uint64_t capture =
        uint64_t{1} << static_cast<size_t>(Feature::kCapture);
    return client && !closed_ && (client->features.load() & capture) &&
           capture::BindGuestCapture(client->Endpoint(id_), std::move(runner),
                                     std::move(providers), std::move(ready));
  }
  CefRefPtr<AlloyGuestMedia> GetMedia() override {
    std::lock_guard guard(media_mutex_);
    if (!media_) {
      auto client = client_.lock();
      if (!client || closed_) return nullptr;
      media_ = media::MakeClient(client->Endpoint(id_));
    }
    return media_;
  }
  bool GetEffectiveProtection(
      const CefString& origin,
      CefRefPtr<AlloyEffectiveProtectionCallback> callback) override {
    auto client = client_.lock();
    auto value = origin.ToString();
    if (!client || closed_ || !callback || value.empty() ||
        value.find('\0') != std::string::npos)
      return false;
    return client->EnqueueExtension(
        Feature::kStatus, id_, kGetStatusProtection, std::move(value),
        [callback = std::move(callback)](ProviderResult result, uint64_t,
                                         std::string payload) {
          StatusProtection data;
          if (result != ProviderResult::kOk ||
              !UnpackStatusProtection(payload, &data)) {
            callback->OnComplete(nullptr);
            return;
          }
          callback->OnComplete(status::MakeProtection({
              data.shields_enabled,
              static_cast<alloy_adblock_mode_t>(data.adblock_mode),
              static_cast<alloy_fingerprint_mode_t>(data.fingerprint_mode),
              data.noscript_enabled,
              static_cast<alloy_cookie_blocking_t>(data.cookie_blocking),
              data.adblock_data_ready, data.custom_filters_active,
              static_cast<alloy_status_embedded_scope_t>(data.embedded_state_scope),
          }));
        });
  }
  CefRefPtr<AlloyGuestStream> GetStream() override {
    std::lock_guard guard(stream_mutex_);
    if (!stream_) {
      auto client = client_.lock();
      if (!client || closed_) return nullptr;
      std::weak_ptr<ClientCore> weak = client;
      stream_ = stream::MakeClient(client->Endpoint(id_),
          [weak](uint64_t child, CefRefPtr<AlloyGuestViewHandler> handler) {
        auto core = weak.lock();
        if (!core || !handler) return false;
        Command command; command.kind = Message::kExtensionViewOffer;
        command.view = child; command.handler = std::move(handler);
        return core->Enqueue(std::move(command), "ACTIVE");
      });
    }
    return stream_;
  }
  CefRefPtr<AlloyGuestIntegration> GetIntegration() override {
    std::lock_guard guard(integration_mutex_);
    if (!integration_) {
      auto client = client_.lock();
      if (!client || closed_) return nullptr;
      integration_ = integration::MakeClient(client->Endpoint(id_));
    }
    return integration_;
  }
  uint64_t Navigate(const CefString& url) override {
    auto client = client_.lock();
    std::string value = url.ToString();
    if (!client || closed_ || value.empty() || value.find('\0') != std::string::npos)
      return 0;
    GURL normalized = url_util::MakeGURL(url, /*fixup=*/false);
    std::string packed;
    if (!normalized.is_valid() || !PackFields({normalized.spec()}, &packed))
      return 0;
    return QueueNavigation(Message::kNavigate, std::move(packed));
  }
  uint64_t GoBack() override { return QueueControl(NavigationControl::kBack); }
  uint64_t GoForward() override { return QueueControl(NavigationControl::kForward); }
  uint64_t Reload(bool ignore_cache) override {
    return QueueControl(ignore_cache ? NavigationControl::kReloadIgnoreCache
                                     : NavigationControl::kReload);
  }
  void Stop() override {
    auto client = client_.lock();
    if (!client || closed_) return;
    Command command;
    command.kind = Message::kNavigationControl;
    command.view = id_;
    if (PackNavigationControl(NavigationControl::kStop, &command.payload))
      client->Enqueue(std::move(command), "ACTIVE");
  }
  CefRefPtr<AlloyGuestAccessibility> GetAccessibility() override {
    std::lock_guard guard(stream_mutex_);
    if (!accessibility_) {
      auto client = client_.lock();
      if (!client || closed_) return nullptr;
      accessibility_ = accessibility::MakeClient(client->Endpoint(id_));
    }
    return accessibility_;
  }
  CefRefPtr<AlloyGuestDevTools> GetDevTools() override {
    return devtools_.Get([this]() -> std::optional<ExtensionEndpoint> {
      auto client = client_.lock();
      if (!client || closed_) return std::nullopt;
      return client->Endpoint(id_);
    });
  }
  void Close() override {
    if (!BeginDrain()) return;
    if (auto client = client_.lock()) {
      Command command;
      command.kind = Message::kCloseView;
      command.view = id_;
      client->Enqueue(std::move(command), "ACTIVE");
    }
  }
  bool BeginDrain() {
    const bool first = !closed_.exchange(true);
    if (auto client = client_.lock())
      client->RetireExtensions(id_, /*draining=*/true);
    return first;
  }
  bool closed() const { return closed_; }
  void Retire() { closed_ = true; }
 private:
  uint64_t QueueControl(NavigationControl control) {
    std::string payload;
    return PackNavigationControl(control, &payload)
        ? QueueNavigation(Message::kNavigationControl, std::move(payload)) : 0;
  }
  uint64_t QueueNavigation(Message kind, std::string payload) {
    auto client = client_.lock();
    if (!client) return 0;
    Command command;
    command.kind = kind;
    command.view = id_;
    command.payload = std::move(payload);
    return client->EnqueueNavigation(std::move(command), closed_);
  }
  const uint64_t id_;
  const std::weak_ptr<ClientCore> client_;
  std::atomic<bool> closed_{false};
  std::mutex stream_mutex_;
  CefRefPtr<AlloyGuestStream> stream_;
  std::mutex integration_mutex_;
  CefRefPtr<AlloyGuestIntegration> integration_;
  CefRefPtr<AlloyGuestAccessibility> accessibility_;
  std::mutex media_mutex_;
  CefRefPtr<AlloyGuestMedia> media_;
  devtools::Endpoints devtools_;
  IMPLEMENT_REFCOUNTING(ViewImpl);
};

struct ViewEntry {
  CefRefPtr<ViewImpl> view;
  CefRefPtr<AlloyGuestViewHandler> handler;
  bool ready = false;
  std::optional<std::pair<uint64_t, Feature>> offer_parent;
};

class SessionImpl final : public AlloyGuestSession {
 public:
  SessionImpl(Settings settings, CefRefPtr<AlloyGuestSessionHandler> handler,
              SessionId id, int wake)
      : settings_(std::move(settings)), handler_(std::move(handler)), id_(id),
        core_(std::make_shared<ClientCore>(wake)),
        certificates_(std::make_shared<certificates::CertificateClient>(
            [weak = std::weak_ptr<ClientCore>(core_)](std::string operation,
                                                      std::string payload) {
              auto core = weak.lock();
              return core && core->EnqueueExtension(
                  Feature::kCertificates, 0, std::move(operation),
                  std::move(payload), {});
            })) {}
  void Start() {
    // Worker ownership ends after final completion. It never joins app UI or
    // calls CEF's app message loop; all application callbacks use this sequence.
    std::thread([self = CefRefPtr<SessionImpl>(this)] { self->Run(); }).detach();
  }
  CefString GetId() override {
    constexpr char hex[] = "0123456789abcdef";
    std::string value;
    for (uint8_t byte : id_) {
      value.push_back(hex[byte >> 4]);
      value.push_back(hex[byte & 15]);
    }
    return value;
  }
  CefString GetState() override { return core_->GetState(); }
  bool Accept() override {
    Command command;
    command.kind = Message::kAccept;
    return core_->Enqueue(std::move(command), "PREPARED");
  }
  bool CreateView(int width, int height,
                  CefRefPtr<AlloyGuestViewHandler> handler) override {
    if (width <= 0 || height <= 0 || !handler)
      return false;
    Command command;
    command.kind = Message::kCreateView;
    command.width = width;
    command.height = height;
    command.handler = std::move(handler);
    return core_->Enqueue(std::move(command), "ACTIVE");
  }
  bool GetTrafficSettings(
      CefRefPtr<AlloyTrafficSettingsCallback> callback) override {
    if (!callback)
      return false;
    return core_->EnqueueGuard(
        kGetGuardTraffic, {},
        [callback = std::move(callback)](ProviderResult result, uint64_t,
                                        std::string payload) {
          GuardTrafficSettings snapshot;
          if (result != ProviderResult::kOk ||
              !UnpackGuardTrafficSettings(payload, &snapshot)) {
            callback->OnComplete(nullptr);
            return;
          }
          alloy::guard::TrafficStates states;
          for (size_t index = 0; index < states.size(); ++index) {
            const auto& state = snapshot[index];
            states[index] = alloy::guard::MakeTrafficSettingState(
                state.enabled, state.managed, state.user_modifiable);
          }
          callback->OnComplete(alloy::guard::MakeTrafficSettings(std::move(states)));
        });
  }
  bool SetTrafficSetting(
      alloy_traffic_setting_t setting,
      bool enabled,
      CefRefPtr<AlloyGuardUpdateCallback> callback) override {
    std::string payload;
    const auto index = static_cast<size_t>(setting);
    if (index >= GuardTrafficSettings{}.size() ||
        !PackFields({std::to_string(index), enabled ? "1" : "0"}, &payload)) {
      return false;
    }
    return UpdateGuard(kSetGuardTraffic, std::move(payload), std::move(callback));
  }
  bool SetAdblockMode(alloy_adblock_mode_t mode,
                      CefRefPtr<AlloyGuardUpdateCallback> callback) override {
    return UpdateGuard(kSetGuardAdblockMode,
                       std::to_string(static_cast<unsigned>(mode)),
                       std::move(callback));
  }
  bool SetBlockEventObserver(
      CefRefPtr<AlloyBlockEventObserver> observer) override {
    return core_->ObserveGuard(std::move(observer));
  }
  bool SetParentalPolicy(CefRefPtr<AlloyParentalPolicy> policy,
                         CefRefPtr<AlloyGuardUpdateCallback> callback) override {
    GuardParentalPolicy value;
    if (policy) {
      value.denied_classes = policy->GetDeniedClasses();
      std::vector<CefString> hosts;
      policy->GetDeniedHosts(hosts);
      for (const auto& host : hosts)
        value.denied_hosts.push_back(host.ToString());
    }
    std::string payload;
    return PackGuardParentalPolicy(value, &payload) &&
           UpdateGuard(kSetGuardPolicy, std::move(payload), std::move(callback));
  }
  bool GetDataReadiness(CefRefPtr<AlloyDataReadinessCallback> callback) override {
    if (!callback)
      return false;
    return core_->EnqueueExtension(
        Feature::kStatus, 0, kGetStatusReadiness, {},
        [callback = std::move(callback)](ProviderResult result, uint64_t,
                                         std::string payload) {
          status::DataReadinessSnapshot data;
          uint64_t subscription = 0;
          if (result != ProviderResult::kOk ||
              !UnpackStatusReadiness(payload, &subscription, &data) ||
              subscription) {
            callback->OnComplete(nullptr);
            return;
          }
          callback->OnComplete(status::MakeReadiness(std::move(data)));
        });
  }
  bool ObserveDataReadiness(
      CefRefPtr<AlloyDataReadinessObserver> observer) override {
    return core_->ObserveReadiness(std::move(observer));
  }
  bool SetCertificateHandler(
      CefRefPtr<AlloyGuestCertificateHandler> handler) override {
    return certificates_->SetHandler(std::move(handler));
  }
  void Close() override { core_->Close(); }
  void Terminate() override { core_->Terminate(); }

 private:
  bool UpdateGuard(std::string operation,
                   std::string payload,
                   CefRefPtr<AlloyGuardUpdateCallback> callback) {
    if (!callback)
      return false;
    return core_->EnqueueGuard(
        std::move(operation), std::move(payload),
        [callback = std::move(callback)](ProviderResult result, uint64_t,
                                        std::string) {
          callback->OnComplete(result == ProviderResult::kOk);
        });
  }

  bool DispatchSessionEvent(const Envelope& envelope, Session& session) {
    ExtensionRequest message;
    if (envelope.owner != Owner{} ||
        !UnpackExtension(envelope.payload, &message) || message.id) {
      return false;
    }
    if (message.feature == Feature::kStatus &&
        message.operation == kStatusReadinessChanged) {
      status::DataReadinessSnapshot data;
      uint64_t subscription = 0;
      if (!UnpackStatusReadiness(message.payload, &subscription, &data) ||
          !subscription)
        return false;
      if (auto observer = core_->ReadinessObserver(subscription))
        observer->OnDataReadinessChanged(status::MakeReadiness(std::move(data)));
      return true;
    }
    if (message.feature == Feature::kCertificates)
      return certificates_->Event(this, message.operation, message.payload);
    GuardBlockEvent event;
    if (message.feature != Feature::kGuard || message.operation != kGuardBlockEvent ||
        !UnpackGuardBlockEvent(message.payload, &event)) {
      return false;
    }
    if (session.state() == State::kActive) {
      if (auto observer = core_->GuardObserver(event.subscription)) {
        observer->OnBlockEvent(alloy::guard::MakeBlockEvent(
            static_cast<alloy_traffic_class_t>(event.traffic_class),
            static_cast<alloy_block_reason_t>(event.reason), event.url_or_host,
            event.entry_point, event.dropped_before, event.view_id,
            event.document_id));
      }
      core_->EnqueueGuard(kConsumeGuardBlockEvent, std::to_string(event.delivery));
    }
    return true;
  }

  void StateChanged(const std::string& state) {
    if (core_->SetState(state)) handler_->OnStateChanged(this, state);
  }
  void CancelView(uint64_t id, const std::string& reason, bool native_closed = false) {
    auto found = views_.find(id);
    if (found == views_.end())
      return;
    ViewEntry entry = std::move(found->second);
    entry.view->Retire();
    auto pending = core_->RetireNavigations(id);
    core_->RetireExtensions(id, /*draining=*/false, native_closed,
                            ViewEndForCancelReason(reason));
    views_.erase(found);
    if (entry.offer_parent)
      if (auto sink = core_->Sink(entry.offer_parent->first, entry.offer_parent->second)) sink->ViewRetired(id);
    if (entry.handler) {
      for (const auto& [request, document] : pending)
        entry.handler->OnNavigationComplete(entry.view, request, document, net::ERR_ABORTED);
      entry.handler->OnClosed(entry.view, reason);
    }
  }
  void CompleteNavigation(const ViewEntry& entry, const Owner& owner, int status,
                          bool same_document = false) {
    if (core_->TakeNavigation(owner, same_document) && entry.handler)
      entry.handler->OnNavigationComplete(entry.view, owner.request, owner.document, status);
  }
  bool Dispatch(Envelope envelope, Session* session, std::string* reason) {
#if BUILDFLAG(ALLOY_ENABLE_DIAGNOSTIC_LOGGING)
    if (envelope.message == Message::kMediaDiagnostic) {
      if (!media_diagnostics_ || !media_diagnostics_active_ ||
          (session->state() != State::kActive && session->state() != State::kClosing) ||
          envelope.owner != Owner{})
        return false;
      auto json = media::DiagnosticJson(envelope.payload);
      if (!json)
        return false;
      WriteMediaDiagnostic(*json);
      return true;
    }
#endif
    if (envelope.message == Message::kGpuPictureMode) {
      if (session->state() != State::kActive || envelope.owner != Owner{} ||
          !startup_gpu_pictures_ || active_gpu_mode_ == GpuPictureMode::kCpuOnly) return false;
      for (auto mode : {GpuPictureMode::kGpu, GpuPictureMode::kCpu, GpuPictureMode::kCpuOnly}) {
        if (envelope.payload != GpuPictureModeName(mode)) continue;
        if (mode == active_gpu_mode_ || !LinuxRecordGpuPictureMode(active_limits_, mode)) return false;
        active_gpu_mode_ = mode;
        // Only this private report changes. OnPrepared snapshots are immutable.
        return true;
      }
      return false;
    }
    if (envelope.message == Message::kExtensionViewOffer) {
      ExtensionRequest offer;
      std::vector<std::string> fields;
      uint64_t values[4] = {};
      if (!UnpackExtension(envelope.payload, &offer) || offer.id ||
          !UnpackFields(offer.payload, 5, &fields)) return false;
      for (size_t i = 0; i < 4; ++i) if (!ParseUnsigned(fields[i], &values[i])) return false;
      Owner opener{values[0], values[1], values[2], values[3]};
      if (!session->ObserveNativeView(envelope.owner)) return false;
      ViewEntry entry{new ViewImpl(envelope.owner.view, core_), nullptr, false};
      const bool admitted = core_->PublishExtensionOwner(envelope.owner);
      if (admitted) entry.offer_parent = std::make_pair(opener.view, offer.feature);
      views_.emplace(envelope.owner.view, std::move(entry));
      auto sink = admitted && session->Owns(opener) ? core_->Sink(opener.view, offer.feature) : nullptr;
      if (sink) {
        std::string payload;
        PackFields({std::to_string(envelope.owner.view), std::move(fields[4])}, &payload);
        sink->Event(opener, std::move(offer.operation), std::move(payload));
      } else {
        Command close; close.kind = Message::kCloseView; close.view = envelope.owner.view;
        core_->Enqueue(std::move(close), "ACTIVE");
      }
      return true;
    }
    if (envelope.message == Message::kExtensionReply) {
      ExtensionResponse reply;
      if (!UnpackExtensionReply(envelope.payload, &reply)) return false;
      ExtensionReplies::Pending pending;
      auto match = pending_extensions_.Take(reply.id, envelope.owner, reply.feature, &pending);
      if (match == ExtensionReplies::Match::kUnknown) return true;
      if (match == ExtensionReplies::Match::kInvalid) return false;
      const bool current = pending.owner == Owner{}
          ? session->state() == State::kActive && !core_->IsClosing()
          : session->Owns(pending.owner);
      bool view_live = session->Find(pending.owner.view).has_value();
      if (pending.feature == Feature::kStatus && pending.view_scoped) {
        const auto view = views_.find(pending.owner.view);
        view_live = view_live && !core_->IsClosing() &&
                    view != views_.end() && !view->second.view->closed();
      }
      reply.result = SettleExtensionReply(pending, reply.result, current,
                                          view_live);
      if (pending.completion) pending.completion(reply.result, reply.completed_us, std::move(reply.payload));
      return true;
    }
    if (envelope.message == Message::kPrepared) {
      std::vector<std::string> fields;
      ProtectionReport report;
      if (!UnpackFields(envelope.payload, 9, &fields) ||
          !ParseProtection(fields[0], &report.filesystem) ||
          fields[5] != "1" || fields[6] != "1" || fields[7] != "1")
        return false;
      uint64_t features = 0;
      auto parsed = std::from_chars(fields[8].data(), fields[8].data() + fields[8].size(), features);
      if (parsed.ec != std::errc() || parsed.ptr != fields[8].data() + fields[8].size() ||
          (features & ~(kKnownFeatures | kGpuPicturesCapability)) ||
          ((features & kGpuPicturesCapability) && !settings_.gpu_frames))
        return false;
      report.bootstrap_before_engine = true;
      report.inherited_handles_closed = true;
      report.runtime_supervision = true;
      report.ram_scratch = fields[2] == "verified-tmpfs";
      if (!session->Prepared(report))
        return false;
      startup_gpu_pictures_ = features & kGpuPicturesCapability;
      // PREPARED reached this client only after supervisor admission and the
      // child's LinuxSandboxPreflight. Developmental admits are not evidence.
      status::ProcessGuestStartupEvidence().RecordPrepared(
          report.filesystem != Protection::kUnavailable,
          settings_.gpu_frames ? std::make_optional(startup_gpu_pictures_)
                               : std::nullopt);
      core_->features = features;
      active_limits_ = fields[4];
      StateChanged("PREPARED");
      if (!core_->IsClosing())
        handler_->OnPrepared(this, new ProtectionImpl(std::move(fields)),
                             new CapabilitiesImpl(features));
      return true;
    }
    if (envelope.message == Message::kActive) {
      if (!session->Activate())
        return false;
#if BUILDFLAG(ALLOY_ENABLE_DIAGNOSTIC_LOGGING)
      media_diagnostics_active_ = media_diagnostics_;
#endif
      StateChanged("ACTIVE");
      return true;
    }
    if (envelope.message == Message::kFailure) {
      *reason = envelope.payload == "incompatible" ? "incompatible" : "failed";
      return false;
    }
    if (envelope.message == Message::kClosed) {
      *reason = "closed";
      return false;
    }
    if (envelope.message == Message::kExtensionEvent && !envelope.owner.view)
      return DispatchSessionEvent(envelope, *session);
    auto found = views_.find(envelope.owner.view);
    if (found == views_.end())
      return true;  // An already retired original owner cannot be resurrected.
    auto view = found->second.view;
    auto handler = found->second.handler;
    if (envelope.message == Message::kViewClosed) {
      session->RetireView(view->GetId());
      CancelView(view->GetId(), envelope.payload == "failed" ? "failed" : "closed",
                 /*native_closed=*/true);
      return true;
    }
    if (envelope.message == Message::kDocumentStarted ||
        envelope.message == Message::kGenerationChanged) {
      if (view->closed()) return true;
      bool observed = envelope.message == Message::kDocumentStarted
          ? session->Observe(envelope.owner) : session->ObserveGeneration(envelope.owner);
      if (observed) {
        if (envelope.message == Message::kDocumentStarted)
          core_->ObserveNavigation(envelope.owner);
        core_->ExtensionOwner(envelope.owner);
      }
      return observed;
    }
    if (envelope.message == Message::kCancel || envelope.message == Message::kNavigationComplete) {
      int status = net::ERR_ABORTED;
      if (envelope.message == Message::kNavigationComplete) {
        const auto& payload = envelope.payload;
        auto parsed = std::from_chars(payload.data(), payload.data() + payload.size(), status);
        if (parsed.ec != std::errc() || parsed.ptr != payload.data() + payload.size())
          return false;
      }
      if (IsAppNavigation(envelope.owner.request)) {
        if (view->closed()) return true;
        const auto current = session->Find(envelope.owner.view);
        const bool live_document = current && current->document == envelope.owner.document &&
                                   current->generation == envelope.owner.generation;
        if (!envelope.owner.document || status == net::ERR_ABORTED || live_document)
          CompleteNavigation(found->second, envelope.owner, status, live_document);
      } else if (!view->closed() && handler &&
                 (envelope.message == Message::kCancel || session->Owns(envelope.owner))) {
        handler->OnNavigationComplete(view, 0, envelope.owner.document, status);
      }
      return true;
    }
    if (envelope.message == Message::kExtensionEvent) {
      ExtensionRequest event;
      if (!UnpackExtension(envelope.payload, &event) || event.id) return false;
      if (event.operation == stream::kInteractionOperation)
        return core_->ReceiveInteraction(event.feature, envelope.owner, event.payload);
      if (!DeliversExtensionEvent(event.feature, event.operation, !view->closed(),
                                  session->Owns(envelope.owner)))
        return true;
      if (auto sink = core_->Sink(envelope.owner.view, event.feature))
        sink->Event(envelope.owner, std::move(event.operation), std::move(event.payload));
      return true;
    }
    if (envelope.message == Message::kNavigationState) {
      // This belongs to the view. A newer document does not make it stale.
      NavigationState state;
      if (!UnpackNavigationState(envelope.payload, &state)) return false;
      if (session->Find(envelope.owner.view) && found->second.ready && !view->closed() && handler)
        handler->OnNavigationStateChanged(view, state.url, state.can_go_back,
                                          state.can_go_forward, state.is_loading);
      return true;
    }
    if (envelope.message == Message::kRendererGone) {
      const auto document = UnpackLostDocument(envelope.payload);
      if (!document) return false;
      if (session->Find(envelope.owner.view) && found->second.ready && !view->closed() && handler)
        handler->OnRendererGone(view, *document);
      return true;
    }
    if (view->closed() || !session->Owns(envelope.owner)) return true;
    if (envelope.message == Message::kViewCreated) {
      if (found->second.ready || !handler)
        return false;
      found->second.ready = true;
      handler->OnReady(view);
      return true;
    }
    if (envelope.message == Message::kTitle) {
      if (handler) handler->OnTitleChanged(view, envelope.owner.document, envelope.payload);
      return true;
    }
    if (envelope.message == Message::kAdvertsHidden) {
      if (handler) handler->OnAdvertsHidden(view, envelope.owner.document);
      return true;
    }
    return envelope.message == Message::kUnavailable;
  }

  void Run() {
    ALLOY_NAME_THIS_THREAD("AlloySession");
    Supervisor child;
    Session session;
    Peer peer(id_);
    std::unique_ptr<stream::ResourceLane> resources;
    std::string reason = "failed";
    StateChanged("STARTING");
    std::string unavailable;
    LaunchOutcome outcome = LaunchOutcome::kCancelled;
    if (!core_->IsClosing()) {
      outcome = StartSupervisor(&child, &unavailable,
          [&](Supervisor* value) { return core_->InstallCustody(value); },
          settings_.developmental && settings_.required == Protection::kUnavailable,
          settings_.gpu_frames ? settings_.gpu_adapter : std::string());
    }
    bool launched = outcome == LaunchOutcome::kReady && core_->Admit();
    if (outcome == LaunchOutcome::kUnavailable && !core_->IsClosing()) {
      status::ProcessGuestStartupEvidence().RecordHostRefusal();
      core_->Close();
      handler_->OnPrepared(this, new ProtectionImpl({"unavailable",
          "{\"before_engine\":true,\"runtime_supervision\":false,\"process_teardown\":\"unavailable\"}",
          "unavailable", "{\"route\":\"unavailable\"}", unavailable}), new CapabilitiesImpl(0));
    }
    if (launched)
      resources = std::make_unique<stream::ResourceLane>(child.resources, id_);
    struct Outgoing {
      Envelope envelope;
      std::shared_ptr<const base::ScopedFD> revocation;
      uint64_t extension = 0;
      Feature feature = Feature::kStream;
      bool resource_sent = false;
      std::shared_ptr<const base::ScopedFD> view_guard = {};
      std::string operation = {};
      base::ScopedFD capture_resource = {};

      bool NeedsResource() const {
        return !resource_sent && (view_guard || capture_resource.is_valid());
      }
    };
    std::deque<Outgoing> outgoing;
    if (launched) {
      Envelope hello;
      hello.message = Message::kHello;
      std::string diagnostic_request;
#if BUILDFLAG(ALLOY_ENABLE_DIAGNOSTIC_LOGGING)
      if (media_diagnostics_)
        diagnostic_request = media::kDiagnosticToken;
#endif
      launched = PackFields({BuildIdentity(), ApiIdentity(), settings_.mode,
                             settings_.network, ProtectionName(settings_.required),
                             settings_.developmental ? "1" : "0", settings_.data_directory,
                             std::to_string(kKnownFeatures), settings_.gpu_adapter,
                             diagnostic_request, settings_.gpu_frames ? "1" : "0"},
                            &hello.payload);
      outgoing.push_back({std::move(hello), {}});
    }
    uint64_t next_request = 1;
    uint64_t next_extension = 1;
    bool running = launched;
    bool closing_started = false;
    bool native_closed = false;
    std::string close_reason;
    auto cancel_command = [this](Command& command, ProviderResult result = ProviderResult::kCancelled) {
      if (command.completion) command.completion(result, 0, {});
      if (command.handler) {
        CefRefPtr<ViewImpl> view = new ViewImpl(command.kind == Message::kExtensionViewOffer ? command.view : 0, core_);
        view->Retire();
        command.handler->OnClosed(view, "cancelled");
      }
    };
    while (running) {
      if (core_->IsTerminated())
        break;
      if (core_->IsClosing() && !closing_started) {
        closing_started = true;
        if (close_reason.empty()) close_reason = "closed";
        bool prepared = session.state() == State::kPrepared || session.state() == State::kActive;
        session.BeginClose();
        certificates_->Close(this);
        for (const auto& [id, entry] : views_) entry.view->BeginDrain();
        StateChanged("CLOSING");
        for (auto& command : core_->TakeCommands()) cancel_command(command);
        if (!prepared)
          break;  // Startup abort: no admitted browser/view needs native close.
        // Finish an already-started logical frame or resource pair, but
        // discard all unsent work.
        if (!outgoing.empty() &&
            (peer.HasPendingSend() || outgoing.front().resource_sent)) {
          auto pending = std::move(outgoing.front());
          outgoing.clear();
          outgoing.push_back(std::move(pending));
        } else {
          outgoing.clear();
        }
        outgoing.push_back({{Message::kClose, {}, 0, {}, {}}, {}});
      }
      auto commands = core_->TakeCommands();
      while (!commands.empty()) {
        Command command = std::move(commands.front());
        commands.pop_front();
        if (core_->IsClosing() ||
            (command.operation != kGuardedPublicationOperation && Revoked(command.revocation)) ||
            Revoked(command.view_guard)) {
          cancel_command(command, core_->IsClosing() ? ProviderResult::kCancelled : ProviderResult::kRetired);
          continue;
        }
        if (command.kind == Message::kExtensionViewOffer) {
          auto found = views_.find(command.view);
          if (found == views_.end() || !found->second.offer_parent ||
              found->second.handler || found->second.ready || found->second.view->closed()) {
            cancel_command(command);
          } else {
            found->second.handler = std::move(command.handler);
          }
          continue;
        }
        Envelope envelope;
        envelope.message = command.kind;
        uint64_t extension = 0;
        if (command.kind == Message::kAccept) {
          if (!session.Accept(settings_.required, settings_.developmental)) {
            close_reason = "refused";
            core_->Close();
            break;
          }
        } else if (command.kind == Message::kCreateView) {
          auto owner = session.CreateView(next_request++);
          if (!owner || !PackFields({std::to_string(command.width),
                                    std::to_string(command.height)}, &envelope.payload)) {
            cancel_command(command);
            running = false;
            break;
          }
          envelope.owner = *owner;
          ViewEntry entry{new ViewImpl(owner->view, core_), command.handler, false};
          views_.emplace(owner->view, std::move(entry));
          if (!core_->PublishExtensionOwner(*owner)) {
            session.RetireView(owner->view);
            CancelView(owner->view, core_->IsClosing() ? "cancelled" : "failed");
            continue;
          }
        } else {
          auto owner = IsSessionScopedCall(command.feature, command.operation)
              ? std::optional<Owner>(Owner{})
              : session.Find(command.view);
          if (!owner) {
            if (command.completion) command.completion(ProviderResult::kCancelled, 0, {});
            continue;
          }
          envelope.owner = *owner;
          if (command.kind == Message::kNavigate || command.kind == Message::kNavigationControl) {
            auto found = views_.find(command.view);
            if (found == views_.end() || found->second.view->closed())
              continue;
            // Consecutive intents from a single client batch have not reached
            // native code. Only the last can start; retire each original ID.
            // History, reload and stop commands each count, so keep them all.
            if (command.kind == Message::kNavigate &&
                !commands.empty() && commands.front().kind == Message::kNavigate &&
                commands.front().view == command.view) {
              CompleteNavigation(found->second, Owner{command.view, 0, command.request, 0},
                                 net::ERR_ABORTED);
              continue;
            }
            envelope.owner.request = command.request;
            envelope.payload = std::move(command.payload);
          } else if (command.kind == Message::kExtensionCall) {
            if (command.original_owner) envelope.owner = *command.original_owner;
            if (next_extension == std::numeric_limits<uint64_t>::max() ||
                !PackExtension({command.feature, next_extension, command.operation,
                                std::move(command.payload)}, &envelope.payload)) {
              if (command.completion) command.completion(ProviderResult::kFailed, 0, {});
              running = false;
              break;
            }
            extension = next_extension++;
            if (!pending_extensions_.Add(extension, {
                envelope.owner, command.feature, std::move(command.completion),
                IsViewScopedCall(command.feature, command.operation)})) {
              running = false;
              break;
            }
          }
        }
        outgoing.push_back({std::move(envelope), std::move(command.revocation), extension,
                            command.feature, false, std::move(command.view_guard),
                            std::move(command.operation), std::move(command.capture_resource)});
      }
      if (!running) {
        for (auto& command : commands) cancel_command(command);
        break;
      }
      if (core_->IsClosing() && !closing_started) {
        for (auto& command : commands) cancel_command(command);
        continue;
      }
      const bool needs_resource = !outgoing.empty() && outgoing.front().NeedsResource();
      pollfd events[] = {{child.channel, static_cast<short>(POLLIN | (outgoing.empty() || needs_resource ? 0 : POLLOUT)), 0},
                         {core_->wake, POLLIN, 0}, {child.pidfd, POLLIN, 0},
                         {closing_started ? -1 : child.resources,
                          static_cast<short>(POLLIN | (needs_resource ? POLLOUT : 0)), 0}};
      int observed;
      do { observed = poll(events, 4, -1); } while (observed < 0 && errno == EINTR);
      if (observed < 0)
        break;
      if (events[1].revents) {
        uint64_t value;
        while (read(core_->wake, &value, sizeof(value)) < 0 && errno == EINTR) {}
      }
      if (core_->IsClosing() && !closing_started)
        continue;
      const bool control_readable = events[0].revents & POLLIN;
      if (control_readable) {
        Envelope envelope;
        if (peer.Receive(child.channel, &envelope)) {
          native_closed = envelope.message == Message::kClosed;
          if (session.CanDispatchControl(envelope.message) &&
              !Dispatch(std::move(envelope), &session, &reason)) break;
        } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
          break;
        }
      }
      if (((events[0].revents | events[3].revents) & POLLOUT) && !outgoing.empty()) {
        auto& next = outgoing.front();
        if (!next.resource_sent && ((next.operation != kGuardedPublicationOperation && Revoked(next.revocation)) ||
            Revoked(next.view_guard)) &&
            peer.DiscardBeforeSend()) {
          ExtensionReplies::Pending cancelled;
          if (pending_extensions_.Take(next.extension, next.envelope.owner, next.feature, &cancelled) !=
              ExtensionReplies::Match::kReady) break;
          if (cancelled.completion) cancelled.completion(ProviderResult::kRetired, 0, {});
          outgoing.pop_front();
        } else if (needs_resource) {
          // Once the resource half is sent, the control half must follow,
          // even if the command is revoked or the client begins closing.
          Envelope pair;
          pair.owner = next.envelope.owner;
          if (!PackExtension({next.feature, next.extension, next.operation, {}}, &pair.payload)) break;
          std::vector<int> handles{next.view_guard ? next.view_guard->get()
                                                    : next.capture_resource.get()};
          if (next.revocation) handles.push_back(next.revocation->get());
          if (resources->Send(std::move(pair), handles)) next.resource_sent = true;
          else if (errno != EAGAIN && errno != EWOULDBLOCK) break;
        } else if (peer.Send(child.channel, next.envelope))
          outgoing.pop_front();
        else if (errno != EAGAIN && errno != EWOULDBLOCK)
          break;
      }
      if (!closing_started && (events[3].revents & POLLIN)) {
        stream::Resource resource;
        if (resources->Receive(&resource)) {
          ExtensionRequest event;
          if (!UnpackExtension(resource.envelope.payload, &event)) break;
          if (auto sink = core_->Sink(resource.envelope.owner.view, event.feature))
            sink->Resource(std::move(resource));
        } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
          break;
        }
      }
      // A peer exit can be reported alongside buffered terminal control.
      // During graceful close keep reading until the barrier or actual EOF.
      if (!(closing_started && control_readable) &&
          ((events[0].revents & (POLLERR | POLLHUP | POLLNVAL)) || events[2].revents ||
           (events[3].revents & (POLLERR | POLLHUP | POLLNVAL))))
        break;
    }
    if (!close_reason.empty())
      reason = close_reason;
    else if (core_->IsClosing() && unavailable.empty())
      reason = "closed";
    core_->Close();
    session.BeginClose();
    certificates_->Close(this);
    if (!closing_started)
      StateChanged(reason == "closed" || reason == "refused" ? "CLOSING" : "FAILED");
    for (auto& command : core_->TakeCommands()) {
      cancel_command(command);
    }
    while (!views_.empty())
      CancelView(views_.begin()->first, reason == "failed" ? "failed" : "cancelled",
                 native_closed);
    pending_extensions_.Cancel();
    core_->ReleaseGuardObserver();
    core_->ReleaseReadinessObserver();
    // EOF is a close request to the supervisor, which serializes it against
    // registration, terminates/reaps members, and only then exits.
    int cleanup = ReapSupervisor(&child);
    if (!core_->ReleaseCustody() || cleanup != 0) {
      reason = "failed";
      StateChanged("FAILED");
    }
    core_->WaitExtensions();
    session.Closed();
    core_->SetState("CLOSED");
    handler_->OnClosed(this, reason);
    handler_ = nullptr;
  }

  const Settings settings_;
  CefRefPtr<AlloyGuestSessionHandler> handler_;
  const SessionId id_;
  const std::shared_ptr<ClientCore> core_;
  const std::shared_ptr<certificates::CertificateClient> certificates_;
#if BUILDFLAG(ALLOY_ENABLE_DIAGNOSTIC_LOGGING)
  const bool media_diagnostics_ = MediaDiagnosticsRequested();
  bool media_diagnostics_active_ = false;
#endif
  std::map<uint64_t, ViewEntry> views_;
  bool startup_gpu_pictures_ = false;
  GpuPictureMode active_gpu_mode_ = GpuPictureMode::kGpu;
  std::string active_limits_;
  ExtensionReplies pending_extensions_;
  IMPLEMENT_REFCOUNTING(SessionImpl);
};
}  // namespace
}  // namespace alloy::guest

bool alloy::capture::BindGuestViewCapture(
    AlloyGuestView* view,
    scoped_refptr<base::SequencedTaskRunner> runner,
    GuestCaptureProviders providers,
    GuestCaptureReady ready) {
  return view && static_cast<guest::ViewImpl*>(view)->BindCapture(
      std::move(runner), std::move(providers), std::move(ready));
}

CefRefPtr<AlloyGuestSettings> AlloyCreateGuestSettings(
    const CefString& storage_mode, const CefString& network_state,
    const CefString& required_protection, bool allow_developmental_unavailable,
    const CefString& read_only_data_directory) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  alloy::guest::Settings settings;
  settings.mode = storage_mode.ToString();
  settings.network = network_state.ToString();
  settings.developmental = allow_developmental_unavailable;
  settings.data_directory = read_only_data_directory.ToString();
  if (!alloy::guest::ParseProtection(required_protection.ToString(), &settings.required) ||
      !alloy::guest::ValidateSettings(settings))
    return nullptr;
  return new alloy::guest::SettingsImpl(std::move(settings));
}

CefRefPtr<AlloyGuestSettings> AlloyCreateGuestGpuSettings(
    const CefString& storage_mode, const CefString& network_state,
    const CefString& required_protection, bool allow_developmental_unavailable,
    const CefString& read_only_data_directory, const CefString& gpu_adapter,
    const CefString& /*gpu_display*/, bool gpu_frames) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  alloy::guest::Settings settings;
  settings.mode = storage_mode.ToString(); settings.network = network_state.ToString();
  settings.developmental = allow_developmental_unavailable;
  settings.data_directory = read_only_data_directory.ToString();
  settings.gpu_adapter = gpu_adapter.ToString();
  settings.gpu_frames = gpu_frames;
  if (settings.gpu_adapter.empty() ||
      !alloy::guest::ParseProtection(required_protection.ToString(), &settings.required) ||
      !alloy::guest::ValidateSettings(settings)) return nullptr;
  return new alloy::guest::SettingsImpl(std::move(settings));
}

CefRefPtr<AlloyGuestSession> AlloyStartGuestSession(
    CefRefPtr<AlloyGuestSettings> settings,
    CefRefPtr<AlloyGuestSessionHandler> handler) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  if (!settings || !handler)
    return nullptr;
  alloy::guest::Settings copied;
  copied.mode = settings->GetStorageMode().ToString();
  copied.network = settings->GetNetworkState().ToString();
  copied.developmental = settings->AllowsDevelopmentalUnavailable();
  copied.data_directory = settings->GetReadOnlyDataDirectory().ToString();
  copied.gpu_adapter = settings->GetGpuAdapter().ToString();
  copied.gpu_frames = settings->UsesGpuFrames();
  if (!alloy::guest::ParseProtection(settings->GetRequiredProtection().ToString(), &copied.required) ||
      !alloy::guest::ValidateSettings(copied))
    return nullptr;
  alloy::guest::SessionId id;
  ssize_t count;
  do { count = getrandom(id.data(), id.size(), 0); } while (count < 0 && errno == EINTR);
  if (count != static_cast<ssize_t>(id.size()))
    return nullptr;
  int wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (wake < 0)
    return nullptr;
  CefRefPtr<alloy::guest::SessionImpl> session =
      new alloy::guest::SessionImpl(std::move(copied), std::move(handler), id, wake);
  session->Start();
  return session;
}
