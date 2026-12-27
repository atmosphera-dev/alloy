// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_STATUS_CAPABILITIES_H_
#define BRAVE_ALLOY_STATUS_CAPABILITIES_H_

#include <optional>
#include <string>

#include "base/synchronization/lock.h"
#include "brave/alloy/status/data_readiness.h"

namespace alloy::status {

enum class Capability {
  kGuestMode,
  kGuestGpuFrames,
  kCaptureProviders,
  kEncryptedProfiles,
  kAdblockShield,
  kSpellcheck,
  kDevToolsProtocol,
  kRegularGpuFrames,
  kGuestDevTools,
  kGuestCertificates,
};

enum class CapabilityState {
  kAvailable,
  kCompiledOut,
  kUnsupportedComposition,
  kUnavailableEnvironment,
  kDataNotReady,
};

struct CapabilityStatus {
  CapabilityState state;
  const char* reason;
};

struct GuestStartupObservation {
  // No result until host admission and protected native PREPARED, or a
  // supervisor environment refusal. GPU reflects the last protected startup
  // that tested its selected adapter; it does not guarantee future sessions.
  std::optional<bool> admitted;
  std::optional<bool> gpu_frames;
};

class GuestStartupEvidence {
 public:
  void RecordPrepared(bool protected_start, std::optional<bool> gpu_frames);
  void RecordHostRefusal();
  GuestStartupObservation Read() const;

 private:
  mutable base::Lock lock_;
  GuestStartupObservation observation_ GUARDED_BY(lock_);
};

GuestStartupEvidence& ProcessGuestStartupEvidence();

struct RegularGpuEvidence {
  bool headless_ozone = false;
  std::string render_node;
  bool copier_ready = false;
  bool gpu_compositing_active = false;
  bool engine_initialized = true;
};

CapabilityStatus ResolveCapability(Capability capability,
                                   bool guest_runtime,
                                   GuestStartupObservation guest,
                                   const DataReadinessSnapshot& data,
                                   const RegularGpuEvidence& regular_gpu = {});
CapabilityStatus QueryCapability(Capability capability,
                                 const DataReadinessSnapshot& data,
                                 const RegularGpuEvidence& regular_gpu = {});

}  // namespace alloy::status

#endif  // BRAVE_ALLOY_STATUS_CAPABILITIES_H_
