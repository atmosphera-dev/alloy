// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <cstdio>
#include <cstring>

#include "include/alloy/alloy_app_network.h"
#include "include/alloy/alloy_capture.h"
#include "include/alloy/alloy_guard.h"
#include "include/alloy/alloy_guest_session.h"
#include "include/alloy/alloy_input.h"
#include "include/alloy/alloy_status.h"
#include "include/cef_api_hash.h"

int main() {
  const char* hash = cef_api_hash(CEF_API_VERSION, 0);
  if (!hash || std::strcmp(hash, CEF_API_HASH_PLATFORM) != 0) {
    std::fputs("SDK API hash mismatch\n", stderr);
    return 1;
  }

  auto settings = AlloyCreateGuestSettings("memory", "keep", "data-writes-denied",
                                           false, "");
  if (!settings || settings->GetRequiredProtection() != "data-writes-denied") {
    std::fputs("Guest settings did not round-trip\n", stderr);
    return 1;
  }
  const uint32_t denied = 1u << ALLOY_TRAFFIC_CLASS_WEB_RTC;
  auto policy = AlloyCreateParentalPolicy(denied, {"Example.test"});
  std::vector<CefString> hosts;
  if (policy)
    policy->GetDeniedHosts(hosts);
  if (!policy || policy->GetDeniedClasses() != denied || hosts.size() != 1 ||
      hosts[0] != "example.test") {
    std::fputs("Guard policy did not round-trip\n", stderr);
    return 1;
  }
  auto capability = AlloyQueryCapability(ALLOY_CAPABILITY_ENCRYPTED_PROFILES);
  if (!capability || capability->GetState() != ALLOY_CAPABILITY_AVAILABLE ||
      !capability->GetReason().empty()) {
    std::fputs("Status capability did not round-trip\n", stderr);
    return 1;
  }
  std::printf("SDK_EXAMPLE_PASS %s\n", hash);
  return 0;
}
