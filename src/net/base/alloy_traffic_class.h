// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef NET_BASE_ALLOY_TRAFFIC_CLASS_H_
#define NET_BASE_ALLOY_TRAFFIC_CLASS_H_

#include <cstdint>
#include <string_view>

namespace net {
enum class AlloyTrafficClass {
#define ALLOY_TRAFFIC_CLASS(symbol, name, dscp) symbol,
#define ALLOY_NO_CLASS(name, dscp)
#include "net/base/alloy_traffic_classes.inc"
#undef ALLOY_NO_CLASS
#undef ALLOY_TRAFFIC_CLASS
};

constexpr int AlloyAnnotationHash(std::string_view id) {
  int hash = 0;
  for (unsigned char c : id) {
    hash = (static_cast<int64_t>(hash) * 31 + c) % 138003713;
  }
  return hash;
}

constexpr bool IsAlloyAppDownloadOwner(int hash) {
  return hash == AlloyAnnotationHash("alloy_app_download");
}

constexpr bool IsAlloyAppPurposeAnnotation(int hash) {
  return hash == AlloyAnnotationHash("alloy_app_adblock_subscription") ||
         hash == AlloyAnnotationHash("alloy_app_embedder_asset") ||
         IsAlloyAppDownloadOwner(hash);
}

// These labels describe continuations, never permission on their own.
constexpr bool IsAlloyDownloadContinuation(int hash) {
  return hash == AlloyAnnotationHash("download_manager_resume") ||
         hash == AlloyAnnotationHash("parallel_download_job");
}

// What the app itself declared (docs/app-network.md), also when a download goes on.
constexpr bool IsAlloyAppDeclared(int annotation, int owner) {
  return IsAlloyAppPurposeAnnotation(annotation) ||
         (IsAlloyDownloadContinuation(annotation) && IsAlloyAppDownloadOwner(owner));
}

constexpr bool IsAlloyPageDownloadOwner(int hash) {
  return hash == AlloyAnnotationHash("renderer_initiated_download") ||
         hash == AlloyAnnotationHash("navigation_url_loader");
}

constexpr bool IsAlloyWorkerScriptLoad(int hash) {
  return hash == AlloyAnnotationHash("worker_script_load");
}

constexpr bool IsAlloyPageWorkerOwner(int hash) {
  return hash == AlloyAnnotationHash("blink_resource_loader") ||
         hash == AlloyAnnotationHash("navigation_url_loader");
}

// Only the browser's validated creator principal and privilege metadata enter
// here, never the worker URL or a renderer-supplied request field. Native
// content uses these privileged scheme names too, avoiding Chrome dependencies.
constexpr int AlloyWorkerOwnerForPrincipal(std::string_view scheme,
                                          bool browser_document) {
  if (scheme.empty()) return 0;
  if (browser_document || scheme == "chrome-extension" ||
      scheme == "isolated-app") {
    return AlloyAnnotationHash("alloy_browser_socket");
  }
  return AlloyAnnotationHash("blink_resource_loader");
}

// Classification is shared by policy and instrumentation; this is never an
// admission decision. A socket always carries its actual originating
// annotation.
constexpr AlloyTrafficClass ClassifyAlloyAnnotation(int hash) {
  using C = AlloyTrafficClass;
  if (hash == 0 || hash == -1 || hash == AlloyAnnotationHash("missing") ||
      hash == AlloyAnnotationHash("undefined") ||
      hash == AlloyAnnotationHash("test")) {
    return C::kUnannotated;
  }
  if (hash == AlloyAnnotationHash("blink_resource_loader") ||
      hash == AlloyAnnotationHash("navigation_url_loader")) {
    return C::kPageLoad;
  }
  if (hash == AlloyAnnotationHash("renderer_initiated_download")) {
    return C::kPageDownload;
  }
  if (hash == AlloyAnnotationHash("service_worker_script_load") ||
      hash == AlloyAnnotationHash("service_worker_update_checker")) {
    return C::kServiceWorker;
  }
  if (hash == AlloyAnnotationHash("websocket_stream") ||
      hash == AlloyAnnotationHash("websocket_basic_stream")) {
    return C::kWebSocket;
  }
  if (hash == AlloyAnnotationHash("alloy_webtransport_page")) {
    return C::kWebTransport;
  }
  if (hash == AlloyAnnotationHash("webrtc_peer_connection") ||
      hash == AlloyAnnotationHash("webrtc_rtc_transport") ||
      hash == AlloyAnnotationHash("alloy_webrtc_manager")) {
    return C::kWebRtc;
  }
  if (hash == AlloyAnnotationHash("favicon_loader") ||
      hash == AlloyAnnotationHash("open_search") ||
      hash == AlloyAnnotationHash("alloy_dns_prefetch") ||
      hash == AlloyAnnotationHash("predictive_preconnect") ||
      hash == AlloyAnnotationHash("search_engine_preconnect") ||
      hash == AlloyAnnotationHash("network_hints_preconnect")) {
    return C::kOnBehalfOfPage;
  }
  if (IsAlloyAppPurposeAnnotation(hash)) {
    return C::kBrowserService;
  }
  return C::kBrowserService;
}

constexpr std::string_view AlloyTrafficClassName(AlloyTrafficClass category) {
  switch (category) {
#define ALLOY_TRAFFIC_CLASS(symbol, name, dscp) \
  case AlloyTrafficClass::symbol:               \
    return name;
#define ALLOY_NO_CLASS(name, dscp)
#include "net/base/alloy_traffic_classes.inc"
#undef ALLOY_NO_CLASS
#undef ALLOY_TRAFFIC_CLASS
  }
  return "unannotated";
}
}  // namespace net
#endif  // NET_BASE_ALLOY_TRAFFIC_CLASS_H_
