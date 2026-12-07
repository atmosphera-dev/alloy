// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_LINUX_LOCK_PROTECTION_H_
#define BRAVE_ALLOY_GUEST_LINUX_LOCK_PROTECTION_H_

// C linkage keeps the single-threaded, static pre-engine entry independent of
// Chromium, libcef, toolkit initialization and the C++ runtime.
#ifdef __cplusplus
extern "C" {
#endif
int alloy_lock_prepare_scratch(void);
int alloy_lock_scratch_fd(void);
int alloy_lock_scratch_valid(void);
int alloy_lock_drop_setup_capability(void);
void alloy_lock_remove_scratch(void);
int alloy_lock_writer_paths(void);
// Optional immutable app-selected DRM render node; never a directory or an
// ambient environment grant. The rule pins the validated character inode.
// A refused render-node rule still applies the full CPU ruleset.
int alloy_lock_enforce(const char* render_node, int* render_granted);
int alloy_lock_preserves(int fd);

#ifdef __cplusplus
}
#include <array>
#include <cstdint>
#include <optional>
#include <string>
struct alloy_guest_bootstrap_facts;
namespace alloy::guest {
// Empty only when the current execution profile permits the required
// native-selected user/PID/network namespace operations.
// The short-lived child does not initialize Chromium or admit page work.
std::string LinuxUserNamespaceUnavailableReason();
struct LinuxSandboxFacts {
  bool observed = false;
  bool browser_nnp = false;
  int browser_seccomp = 0;
  bool renderer_nnp = false;
  int renderer_seccomp = 0;
  uint64_t renderer_capabilities = 0;
  int native_flags = 0;
  std::string route;
};
enum class StartupCompositor { kSoftware, kGpu };
enum class GpuPictureMode { kGpu, kCpu, kCpuOnly };
const char* GpuPictureModeName(GpuPictureMode mode);
// These are report values, not session policy or a second extension dispatcher.
std::optional<std::array<std::string, 5>> LinuxProtectionFields(
    int abi, const LinuxSandboxFacts& sandbox, bool developmental_unavailable = false,
    const std::string& granted_render_node = {},
    const std::string& requested_render_node = {}, bool gpu_ready = false,
    bool gpu_node_usable = false,
    StartupCompositor startup_compositor = StartupCompositor::kSoftware);
std::optional<std::array<std::string, 5>> LinuxProtectionFieldsFromBootstrap(
    int abi, const LinuxSandboxFacts& sandbox,
    const alloy_guest_bootstrap_facts& validated_facts, bool gpu_ready,
    bool gpu_node_usable, StartupCompositor startup_compositor);
// Replaces only the live availability text, never the startup compositor or grant.
bool LinuxRecordGpuPictureMode(std::string& limits_json, GpuPictureMode mode);
}  // namespace alloy::guest
#endif
#endif
