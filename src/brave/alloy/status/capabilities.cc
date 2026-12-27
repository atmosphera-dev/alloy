// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/status/capabilities.h"

#include "base/no_destructor.h"
#include "build/build_config.h"
#include "components/spellcheck/spellcheck_buildflags.h"

#if BUILDFLAG(IS_LINUX)
#include "base/process/alloy_guest_runtime.h"
#include "brave/alloy/gpu/gpu_types.h"
#endif

namespace alloy::status {
namespace {

constexpr CapabilityStatus kAvailable{CapabilityState::kAvailable, ""};

CapabilityStatus GuestCapability(Capability capability,
                                 bool guest_runtime,
                                 GuestStartupObservation startup) {
#if BUILDFLAG(IS_LINUX)
  if (guest_runtime) {
    return {CapabilityState::kUnsupportedComposition,
            "a guest cannot host another guest"};
  }
  if (!startup.admitted.has_value()) {
    return {CapabilityState::kUnavailableEnvironment,
            "protected guest startup has not been verified"};
  }
  if (!*startup.admitted) {
    return {CapabilityState::kUnavailableEnvironment,
            "the host refused guest admission"};
  }
  if (capability == Capability::kGuestMode ||
      capability == Capability::kGuestDevTools ||
      capability == Capability::kGuestCertificates) {
    return kAvailable;
  }
  if (!startup.gpu_frames.has_value()) {
    return {CapabilityState::kUnavailableEnvironment,
            "guest GPU frames have not passed startup preflight"};
  }
  return *startup.gpu_frames
             ? kAvailable
             : CapabilityStatus{CapabilityState::kUnavailableEnvironment,
                                "guest GPU frame preflight did not succeed"};
#else
  return {CapabilityState::kCompiledOut, "guest support requires Linux"};
#endif
}

CapabilityStatus RegularGpuCapability(bool guest_runtime,
                                      const RegularGpuEvidence& evidence) {
#if BUILDFLAG(IS_LINUX)
  if (guest_runtime) {
    return {CapabilityState::kUnsupportedComposition,
            "regular GPU frames require a regular browser"};
  }
  if (!evidence.headless_ozone) {
    return {CapabilityState::kUnavailableEnvironment,
            "regular GPU frames require --ozone-platform=headless"};
  }
  if (evidence.render_node.empty()) {
    return {CapabilityState::kUnavailableEnvironment,
            "regular GPU frames require --alloy-headless-render-node"};
  }
  if (!alloy::gpu::GpuAdapterPath(evidence.render_node)) {
    return {CapabilityState::kUnavailableEnvironment,
            "configured --alloy-headless-render-node is invalid"};
  }
  if (!evidence.engine_initialized) {
    return {CapabilityState::kUnavailableEnvironment,
            "browser engine is not initialized"};
  }
  if (!evidence.gpu_compositing_active) {
    return {CapabilityState::kUnavailableEnvironment,
            "GPU compositing is disabled or exhausted"};
  }
  if (!evidence.copier_ready) {
    return {CapabilityState::kUnavailableEnvironment,
            "native GBM/EGL DMA-BUF copier probe failed"};
  }
  return kAvailable;
#else
  return {CapabilityState::kCompiledOut, "regular GPU frames require Linux"};
#endif
}

}  // namespace

void GuestStartupEvidence::RecordPrepared(bool protected_start,
                                         std::optional<bool> gpu_frames) {
  if (!protected_start) {
    return;
  }
  base::AutoLock lock(lock_);
  observation_.admitted = true;
  if (gpu_frames.has_value()) {
    observation_.gpu_frames = gpu_frames;
  }
}

void GuestStartupEvidence::RecordHostRefusal() {
  base::AutoLock lock(lock_);
  observation_ = {false, std::nullopt};
}

GuestStartupObservation GuestStartupEvidence::Read() const {
  base::AutoLock lock(lock_);
  return observation_;
}

GuestStartupEvidence& ProcessGuestStartupEvidence() {
  static base::NoDestructor<GuestStartupEvidence> evidence;
  return *evidence;
}

CapabilityStatus ResolveCapability(Capability capability,
                                   bool guest_runtime,
                                   GuestStartupObservation guest,
                                   const DataReadinessSnapshot& data,
                                   const RegularGpuEvidence& regular_gpu) {
  switch (capability) {
    case Capability::kGuestMode:
    case Capability::kGuestGpuFrames:
    case Capability::kGuestDevTools:
    case Capability::kGuestCertificates:
      return GuestCapability(capability, guest_runtime, guest);
    case Capability::kRegularGpuFrames:
      return RegularGpuCapability(guest_runtime, regular_gpu);
    case Capability::kCaptureProviders:
#if BUILDFLAG(IS_LINUX)
      return kAvailable;
#else
      return {CapabilityState::kCompiledOut,
              "capture providers require Linux"};
#endif
    case Capability::kEncryptedProfiles:
    case Capability::kDevToolsProtocol:
      return guest_runtime
                 ? CapabilityStatus{
                       CapabilityState::kUnsupportedComposition,
                       "this capability requires a regular browser"}
                 : kAvailable;
    case Capability::kAdblockShield:
      return HasBundledAdblockData(data)
                 ? kAvailable
                 : CapabilityStatus{CapabilityState::kDataNotReady,
                                    "bundled adblock data is not ready"};
    case Capability::kSpellcheck:
#if BUILDFLAG(ENABLE_SPELLCHECK) && BUILDFLAG(USE_RENDERER_SPELLCHECKER)
      return data.Get(DataProvider::kSpellcheckDictionary).state ==
                     DataState::kReady
                 ? kAvailable
                 : CapabilityStatus{CapabilityState::kDataNotReady,
                                    "bundled dictionaries are not ready"};
#else
      return {CapabilityState::kCompiledOut,
              "bundled dictionary support was not built"};
#endif
  }
}

CapabilityStatus QueryCapability(Capability capability,
                                 const DataReadinessSnapshot& data,
                                 const RegularGpuEvidence& regular_gpu) {
  bool guest_runtime = false;
#if BUILDFLAG(IS_LINUX)
  guest_runtime = alloy_guest_is_runtime();
#endif
  return ResolveCapability(capability, guest_runtime,
                           ProcessGuestStartupEvidence().Read(), data,
                           regular_gpu);
}

}  // namespace alloy::status
