// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/linux_lock/protection.h"

#include <cerrno>
#include <fcntl.h>
#include <sched.h>
#include <sys/wait.h>
#include <unistd.h>
#include "base/files/file_path.h"
#include "base/files/file_util.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/process/alloy_guest_runtime.h"
#include "base/strings/string_util.h"
#include "base/values.h"

namespace alloy::guest {
std::string LinuxUserNamespaceUnavailableReason() {
  // Match NamespaceSandbox::LaunchProcessWithOptions on this pin: USER is
  // mandatory, while PID/NET are selected when their proc namespace entries
  // exist. Do not invent a stricter kernel configuration requirement.
  if (access("/proc/self/ns/user", F_OK))
    return "userns-unavailable:kernel-user-namespace-entry-unavailable";
  int namespace_types = 0;
  if (!access("/proc/self/ns/pid", F_OK)) namespace_types |= CLONE_NEWPID;
  if (!access("/proc/self/ns/net", F_OK)) namespace_types |= CLONE_NEWNET;
  int descriptors[2];
  if (pipe2(descriptors, O_CLOEXEC))
    return "userns-probe-pipe-errno-" + std::to_string(errno);
  pid_t child = fork();
  if (!child) {
    close(descriptors[0]);
    // Ubuntu can allow NEWUSER while transitioning the child into AppArmor's
    // unprivileged_userns profile, which then denies namespace CAP_SYS_ADMIN.
    // Probe the PID/network operations the native route actually needs too;
    // accepting a syscall's existence alone is not sandbox availability.
    int result[2] = {unshare(CLONE_NEWUSER) ? errno : 0, 1};
    if (!result[0]) {
      result[1] = 2;
      if (namespace_types && unshare(namespace_types)) result[0] = errno;
    }
    ssize_t sent;
    do { sent = write(descriptors[1], result, sizeof(result)); } while (sent < 0 && errno == EINTR);
    _exit(sent == sizeof(result) ? 0 : 1);
  }
  close(descriptors[1]);
  int result[2] = {0, 0};
  ssize_t received;
  do { received = read(descriptors[0], result, sizeof(result)); } while (received < 0 && errno == EINTR);
  close(descriptors[0]);
  int status = 0;
  pid_t reaped = -1;
  if (child > 0) {
    do { reaped = waitpid(child, &status, 0); } while (reaped < 0 && errno == EINTR);
  }
  if (child < 0 || reaped != child || !WIFEXITED(status) || WEXITSTATUS(status) || received != sizeof(result))
    return "userns-probe-failed";
  int error = result[0];
  if (!error) return {};
  std::string reason = "userns-unavailable:unshare-errno-" + std::to_string(error);
  const char* operation = "user";
  if (result[1] == 2) {
    operation = namespace_types == (CLONE_NEWPID | CLONE_NEWNET) ? "pid-and-network"
        : (namespace_types & CLONE_NEWPID) ? "pid" : "network";
  }
  reason += ":operation=" + std::string(operation);
  if (error == EACCES) reason += ":LSM-access-denied";
  else if (error == EPERM) reason += ":kernel-or-security-policy-denied";
  else if (error == EINVAL || error == ENOSYS) reason += ":required-namespace-unsupported";
  else if (error == ENOSPC || error == EUSERS) reason += ":namespace-limit-reached";
  // Observed settings disambiguate policy/limits without claiming an errno
  // uniquely identifies AppArmor, CONFIG_USER_NS or any one kernel control.
  for (const char* path : {"/proc/sys/kernel/unprivileged_userns_clone",
                          "/proc/sys/user/max_user_namespaces",
                          "/proc/sys/kernel/apparmor_restrict_unprivileged_userns"}) {
    std::string value;
    if (base::ReadFileToString(base::FilePath(path), &value))
      reason += ";" + std::string(path) + "=" + std::string(base::TrimWhitespaceASCII(value, base::TRIM_ALL));
  }
  return reason;
}

std::optional<std::array<std::string, 5>> LinuxProtectionFields(
    int abi, const LinuxSandboxFacts& sandbox, bool developmental_unavailable,
    const std::string& render_node, const std::string& requested_render_node,
    bool gpu_ready, bool gpu_node_usable, StartupCompositor startup_compositor) {
  if ((developmental_unavailable ? abi != 0 : abi < 3) ||
      !sandbox.observed || !sandbox.browser_nnp ||
      !sandbox.renderer_nnp || sandbox.renderer_seccomp != 2 ||
      sandbox.renderer_capabilities ||
      sandbox.route != "userns")
    return std::nullopt;

  base::DictValue coverage;
  coverage.Set("before_engine", true);
  coverage.Set("browser", developmental_unavailable ? "unavailable" : "landlock");
  coverage.Set("ordinary_fork_exec", developmental_unavailable ? "no-filesystem-enforcement" : "inherited-landlock");
  coverage.Set("zygote_forks", developmental_unavailable ? "no-filesystem-enforcement" : "inherited-landlock");
  coverage.Set("runtime_supervision", "registered-native-entries-and-pidfds");
  coverage.Set("process_enclosure", "clone3-CLONE_PIDFD-CLONE_NEWUSER-CLONE_NEWPID; init-death-kernel-kill-and-reap");
  coverage.Set("process_view", "private-PID-namespace-procfs; separate-POSIX-session");
  coverage.Set("setuid_entry", "disabled-in-guest-mode");
  coverage.Set("flatpak_external_entries", "unavailable");
  coverage.Set("snap_external_entries", "unavailable");
  base::ListValue trusted;
  trusted.Append("static-unprivileged-supervisor-without-engine-payload");
  trusted.Append("fixed-static-enclosure-init; private-kernel-exit-status; no-engine-payload");
  trusted.Append("fixed-static-bootstrap-teardown-probe; no-engine-payload");
  coverage.Set("trusted_setup", std::move(trusted));

  base::DictValue native;
  native.Set("route", sandbox.route);
  native.Set("zygote_status_flags", sandbox.native_flags);
  base::DictValue browser;
  browser.Set("no_new_privs", sandbox.browser_nnp);
  browser.Set("seccomp", sandbox.browser_seccomp);
  native.Set("browser", std::move(browser));
  base::DictValue renderer;
  renderer.Set("observed_after_blank_load", sandbox.observed);
  renderer.Set("no_new_privs", sandbox.renderer_nnp);
  renderer.Set("seccomp", sandbox.renderer_seccomp);
  renderer.Set("effective_capabilities_decimal", std::to_string(sandbox.renderer_capabilities));
  native.Set("renderer", std::move(renderer));
  native.Set("other_roles", "upstream-role-specific; no blanket-seccomp-claim");
  native.Set("setuid_helper", "never-used-in-guest-mode");
  native.Set("oom_adjustment", developmental_unavailable ? "upstream-native" : "native-truncating-writes-refused; renderer-scores-inherited");

  base::DictValue limits;
  limits.Set("backend", developmental_unavailable ? "unavailable" : "landlock");
  limits.Set("abi", abi);
  limits.Set("handled", developmental_unavailable ? "none; filesystem-writes-not-denied; managed-writer-redirection-only" : "write,truncate,create,remove,rename,link; device-node-creation-denied-even-in-RAM");
  limits.Set("procfs_exception", developmental_unavailable ? "not-restricted on private procfs" : "WRITE_FILE across private procfs, not per-PID; no truncate/create/remove grant");
  limits.Set("process_isolation", "not-isolated-from-other-same-user-processes-for-ambient-IPC; PID/procfs-view-and-POSIX-session-are-private; not-a-distinct-host-UID; non-process-procfs-controls-not-virtualized");
  limits.Set("device_exceptions", developmental_unavailable ? "not-restricted" : "/dev/null,/dev/random,/dev/urandom WRITE_FILE");
  limits.Set("desktop_handoff", "no app display or session bus environment, endpoint or descriptor");
  limits.Set("startup_compositor", startup_compositor == StartupCompositor::kGpu ? "gpu" : "software");
  if (requested_render_node.empty()) {
    limits.Set("gpu_pictures", "GPU pictures not requested");
  } else {
    limits.Set("requested_render_node", requested_render_node);
    limits.Set("gpu_pictures", gpu_ready ? "GPU pictures available: display-less DMA-BUF"
        : gpu_node_usable ? "GPU pictures unavailable: display-less allocator or capture failed"
                          : "GPU pictures unavailable: selected render node unavailable");
  }
  if (!developmental_unavailable && !render_node.empty()) {
    limits.Set("render_device_exception", render_node + " WRITE_FILE; app-selected DRM render inode only; no truncate/create/remove");
  }
  limits.Set("metadata_and_atime", "not-refused-by-Landlock");
  limits.Set("preopened_capabilities", "Landlock-does-not-revoke; bootstrap-closes-ungranted-FDs-and-replaces-stdio; exec-discards-old-mappings");
  limits.Set("setup_directory_capabilities", "supervisor-only; dropped-before-engine");
  limits.Set("ipc_device_boundary", "not-OS-enforced; connector-availability-is-separate");
  limits.Set("namespace_filesystem_and_packages", "unavailable-until-real-backend-proofs");
  limits.Set("physical_storage", "RAM-may-swap-or-hibernate; OS-audit/core/external-service-effects-outside-boundary");
  limits.Set("scratch_failure", "no-durable-fallback; loss-or-exhaustion-ends-session");
  limits.Set("scratch_lifetime", "private-enclosure-tmpfs; 1-GiB-limit; noexec,nosuid,nodev; no-named-shared-root; kernel-reclaims-after-last-reference");
  limits.Set("same_user_observer", "same-user-process-inspection-can-read-private-scratch; observer-handle-retains-memory-after-exit; not-a-tenant-boundary");

  auto encoded_coverage = base::WriteJson(coverage);
  auto encoded_native = base::WriteJson(native);
  auto encoded_limits = base::WriteJson(limits);
  if (!encoded_coverage || !encoded_native || !encoded_limits) return std::nullopt;
  return std::array<std::string, 5>{developmental_unavailable ? "unavailable" : "data-writes-denied", std::move(*encoded_coverage),
      "verified-tmpfs", std::move(*encoded_native), std::move(*encoded_limits)};
}
std::optional<std::array<std::string, 5>> LinuxProtectionFieldsFromBootstrap(
    int abi, const LinuxSandboxFacts& sandbox,
    const alloy_guest_bootstrap_facts& validated_facts, bool gpu_ready,
    bool gpu_node_usable, StartupCompositor startup_compositor) {
  const std::string requested_node = validated_facts.gpu_adapter;
  return LinuxProtectionFields(abi, sandbox, validated_facts.developmental_unavailable,
      validated_facts.gpu_granted ? requested_node : std::string(), requested_node,
      gpu_ready, gpu_node_usable, startup_compositor);
}

const char* GpuPictureModeName(GpuPictureMode mode) {
  switch (mode) {
    case GpuPictureMode::kGpu: return "gpu";
    case GpuPictureMode::kCpu: return "cpu";
    case GpuPictureMode::kCpuOnly: return "cpu-only";
  }
}
bool LinuxRecordGpuPictureMode(std::string& limits_json, GpuPictureMode mode) {
  auto limits = base::JSONReader::ReadDict(limits_json, base::JSON_PARSE_RFC);
  if (!limits || !limits->FindString("requested_render_node")) return false;
  switch (mode) {
    case GpuPictureMode::kGpu:
      limits->Set("gpu_pictures", "GPU pictures available: display-less DMA-BUF");
      break;
    case GpuPictureMode::kCpu:
      limits->Set("gpu_pictures", "GPU pictures recovering; using shared memory");
      break;
    case GpuPictureMode::kCpuOnly:
      limits->Set("gpu_pictures", "GPU pictures unavailable for this session; using shared memory");
      break;
  }
  auto encoded = base::WriteJson(*limits);
  if (!encoded) return false;
  limits_json = std::move(*encoded);
  return true;
}
}  // namespace alloy::guest
