// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <stdio.h>
#include <string.h>

#include "include/capi/alloy/alloy_app_network_capi.h"
#include "include/capi/alloy/alloy_capture_capi.h"
#include "include/capi/alloy/alloy_guard_capi.h"
#include "include/capi/alloy/alloy_guest_session_capi.h"
#include "include/capi/alloy/alloy_input_capi.h"
#include "include/capi/alloy/alloy_status_capi.h"
#include "include/cef_api_hash.h"

int main(void) {
  const char* hash = cef_api_hash(CEF_API_VERSION, 0);
  if (!hash || strcmp(hash, CEF_API_HASH_PLATFORM) != 0) {
    fputs("SDK API hash mismatch\n", stderr);
    return 1;
  }

  cef_string_t mode = {0}, network = {0}, protection = {0};
  alloy_guest_settings_t* settings = NULL;
  if (cef_string_from_ascii("memory", strlen("memory"), &mode) &&
      cef_string_from_ascii("keep", strlen("keep"), &network) &&
      cef_string_from_ascii("data-writes-denied", strlen("data-writes-denied"),
                            &protection)) {
    settings = alloy_create_guest_settings(&mode, &network, &protection, 0, NULL);
  }

  int matches = 0;
  if (settings) {
    cef_string_userfree_t actual = settings->get_required_protection(settings);
    matches = actual && cef_string_utf16_cmp(actual, &protection) == 0;
    if (actual)
      cef_string_userfree_free(actual);
    settings->base.release(&settings->base);
  }
  cef_string_clear(&mode);
  cef_string_clear(&network);
  cef_string_clear(&protection);
  if (!matches) {
    fputs("Guest settings did not round-trip\n", stderr);
    return 1;
  }
  const uint32_t denied = 1u << ALLOY_TRAFFIC_CLASS_WEB_RTC;
  cef_string_list_t hosts = cef_string_list_alloc();
  alloy_parental_policy_t* policy = alloy_create_parental_policy(denied, hosts);
  cef_string_list_free(hosts);
  const int policy_matches =
      policy && policy->get_denied_classes(policy) == denied;
  if (policy)
    policy->base.release(&policy->base);
  if (!policy_matches) {
    fputs("Guard policy did not round-trip\n", stderr);
    return 1;
  }
  alloy_capability_status_t* status =
      alloy_query_capability(ALLOY_CAPABILITY_ENCRYPTED_PROFILES);
  const int capability_matches =
      status && status->get_state(status) == ALLOY_CAPABILITY_AVAILABLE;
  if (status)
    status->base.release(&status->base);
  if (!capability_matches) {
    fputs("Status capability did not round-trip\n", stderr);
    return 1;
  }
  printf("SDK_EXAMPLE_PASS %s\n", hash);
  return 0;
}
