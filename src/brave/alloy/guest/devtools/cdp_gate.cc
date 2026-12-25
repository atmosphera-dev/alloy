// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/devtools/cdp_gate.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/numerics/safe_conversions.h"
#include "base/strings/string_number_conversions.h"
#include "base/values.h"

namespace alloy::guest::devtools {
namespace {

constexpr auto kDomainGroups = std::to_array<std::string_view>({
    "Runtime",
    "Log",
    "DOM",
    "CSS",
    "Page",
    "Network",
    "Fetch",
    "IO",
    "Performance",
    "Emulation",
});

// Default-deny allowlist of guest-permitted CDP methods. Excluded explicitly:
// Input.*, Target.*, Browser.*, Tracing.*, Profiler.*, HeapProfiler.*,
// Storage.*, DOM.setFileInputFiles, DOM.getFileInfo, Page.setDownloadBehavior,
// Page.printToPDF, Page.startScreencast, Page.close, and
// Network.loadNetworkResource. IO allows read/close only.
constexpr auto kAllowedMethods = std::to_array<std::string_view>({
    // Runtime
    "Runtime.addBinding",
    "Runtime.awaitPromise",
    "Runtime.callFunctionOn",
    "Runtime.compileScript",
    "Runtime.disable",
    "Runtime.discardConsoleEntries",
    "Runtime.enable",
    "Runtime.evaluate",
    "Runtime.getExceptionDetails",
    "Runtime.getHeapUsage",
    "Runtime.getIsolateId",
    "Runtime.getProperties",
    "Runtime.globalLexicalScopeNames",
    "Runtime.queryObjects",
    "Runtime.releaseObject",
    "Runtime.releaseObjectGroup",
    "Runtime.removeBinding",
    "Runtime.runIfWaitingForDebugger",
    "Runtime.runScript",
    "Runtime.setAsyncCallStackDepth",
    "Runtime.setCustomObjectFormatterEnabled",
    "Runtime.setMaxCallStackSizeToCapture",
    "Runtime.terminateExecution",
    // Log
    "Log.clear",
    "Log.disable",
    "Log.enable",
    "Log.startViolationsReport",
    "Log.stopViolationsReport",
    // DOM
    "DOM.collectClassNamesFromSubtree",
    "DOM.copyTo",
    "DOM.describeNode",
    "DOM.disable",
    "DOM.discardSearchResults",
    "DOM.enable",
    "DOM.focus",
    "DOM.getAttributes",
    "DOM.getBoxModel",
    "DOM.getContainerForNode",
    "DOM.getContentQuads",
    "DOM.getDocument",
    "DOM.getFlattenedDocument",
    "DOM.getFrameOwner",
    "DOM.getNodeForLocation",
    "DOM.getNodeStackTraces",
    "DOM.getOuterHTML",
    "DOM.getQueryingDescendantsForContainer",
    "DOM.getRelayoutBoundary",
    "DOM.getSearchResults",
    "DOM.getTopLayerElements",
    "DOM.markUndoableState",
    "DOM.moveTo",
    "DOM.performSearch",
    "DOM.pushNodeByPathToFrontend",
    "DOM.pushNodesByBackendIdsToFrontend",
    "DOM.querySelector",
    "DOM.querySelectorAll",
    "DOM.redo",
    "DOM.removeAttribute",
    "DOM.removeNode",
    "DOM.requestChildNodes",
    "DOM.requestNode",
    "DOM.resolveNode",
    "DOM.scrollIntoViewIfNeeded",
    "DOM.setAttributeValue",
    "DOM.setAttributesAsText",
    "DOM.setInspectedNode",
    "DOM.setNodeName",
    "DOM.setNodeStackTracesEnabled",
    "DOM.setNodeValue",
    "DOM.setOuterHTML",
    "DOM.undo",
    // CSS
    "CSS.addRule",
    "CSS.collectClassNames",
    "CSS.createStyleSheet",
    "CSS.disable",
    "CSS.enable",
    "CSS.forcePseudoState",
    "CSS.forceStartingStyle",
    "CSS.getBackgroundColors",
    "CSS.getComputedStyleForNode",
    "CSS.getInlineStylesForNode",
    "CSS.getLayersForNode",
    "CSS.getLocationForSelector",
    "CSS.getMatchedStylesForNode",
    "CSS.getMediaQueries",
    "CSS.getPlatformFontsForNode",
    "CSS.getStyleSheetText",
    "CSS.setContainerQueryText",
    "CSS.setEffectivePropertyValueForNode",
    "CSS.setKeyframeKey",
    "CSS.setLocalFontsEnabled",
    "CSS.setMediaText",
    "CSS.setPropertyRulePropertyName",
    "CSS.setRuleSelector",
    "CSS.setScopeText",
    "CSS.setStyleSheetText",
    "CSS.setStyleTexts",
    "CSS.setSupportsText",
    "CSS.startRuleUsageTracking",
    "CSS.stopRuleUsageTracking",
    "CSS.takeComputedStyleUpdates",
    "CSS.takeCoverageDelta",
    "CSS.trackComputedStyleUpdates",
    // Page
    "Page.addScriptToEvaluateOnNewDocument",
    "Page.bringToFront",
    "Page.captureScreenshot",
    "Page.clearCompilationCache",
    "Page.createIsolatedWorld",
    "Page.disable",
    "Page.enable",
    "Page.getAppId",
    "Page.getAppManifest",
    "Page.getFrameTree",
    "Page.getInstallabilityErrors",
    "Page.getLayoutMetrics",
    "Page.getManifestIcons",
    "Page.getNavigationHistory",
    "Page.getOriginTrials",
    "Page.getPermissionsPolicyState",
    "Page.getResourceContent",
    "Page.getResourceTree",
    "Page.handleJavaScriptDialog",
    "Page.navigate",
    "Page.navigateToHistoryEntry",
    "Page.reload",
    "Page.removeScriptToEvaluateOnNewDocument",
    "Page.resetNavigationHistory",
    "Page.setDocumentContent",
    "Page.setFontFamilies",
    "Page.setFontSizes",
    "Page.setLifecycleEventsEnabled",
    "Page.setPrerenderingAllowed",
    "Page.setWebLifecycleState",
    "Page.stopLoading",
    // Network
    "Network.canClearBrowserCache",
    "Network.canClearBrowserCookies",
    "Network.clearAcceptedEncodingsOverride",
    "Network.clearBrowserCache",
    "Network.clearBrowserCookies",
    "Network.deleteCookies",
    "Network.disable",
    "Network.emulateNetworkConditions",
    "Network.enable",
    "Network.getAllCookies",
    "Network.getCertificate",
    "Network.getCookies",
    "Network.getRequestPostData",
    "Network.getResponseBody",
    "Network.getResponseBodyForInterception",
    "Network.replayXHR",
    "Network.searchInResponseBody",
    "Network.setAcceptedEncodings",
    "Network.setBlockedURLs",
    "Network.setBypassServiceWorker",
    "Network.setCacheDisabled",
    "Network.setCookie",
    "Network.setCookies",
    "Network.setExtraHTTPHeaders",
    "Network.setUserAgentOverride",
    "Network.streamResourceContent",
    "Network.takeResponseBodyForInterceptionAsStream",
    // Fetch
    "Fetch.continueRequest",
    "Fetch.continueResponse",
    "Fetch.continueWithAuth",
    "Fetch.disable",
    "Fetch.enable",
    "Fetch.failRequest",
    "Fetch.fulfillRequest",
    "Fetch.getResponseBody",
    "Fetch.takeResponseBodyAsStream",
    // IO
    "IO.close",
    "IO.read",
    // Performance
    "Performance.disable",
    "Performance.enable",
    "Performance.getMetrics",
    "Performance.setTimeDomain",
    // Emulation
    "Emulation.canEmulate",
    "Emulation.clearDeviceMetricsOverride",
    "Emulation.clearDevicePostureOverride",
    "Emulation.clearGeolocationOverride",
    "Emulation.clearIdleOverride",
    "Emulation.resetPageScaleFactor",
    "Emulation.setAutoDarkModeOverride",
    "Emulation.setCPUThrottlingRate",
    "Emulation.setDefaultBackgroundColorOverride",
    "Emulation.setDeviceMetricsOverride",
    "Emulation.setDevicePostureOverride",
    "Emulation.setDisabledImageTypes",
    "Emulation.setDocumentCookieDisabled",
    "Emulation.setEmulatedMedia",
    "Emulation.setEmulatedVisionDeficiency",
    "Emulation.setFocusEmulationEnabled",
    "Emulation.setGeolocationOverride",
    "Emulation.setHardwareConcurrencyOverride",
    "Emulation.setIdleOverride",
    "Emulation.setLocaleOverride",
    "Emulation.setPageScaleFactor",
    "Emulation.setScriptExecutionDisabled",
    "Emulation.setScrollbarsHidden",
    "Emulation.setTimezoneOverride",
    "Emulation.setTouchEmulationEnabled",
    "Emulation.setUserAgentOverride",
    "Emulation.setVirtualTimePolicy",
});

constexpr int kJsonRpcMethodNotFound = -32601;
constexpr double kMaxSafeJsonInteger = 9007199254740991.0;

bool IsAllowlistedMethod(std::string_view method) {
  return std::find(kAllowedMethods.begin(), kAllowedMethods.end(), method) !=
         kAllowedMethods.end();
}

CdpGateResult MakeRefusal(const std::string& id_json,
                          const base::Value& id_value,
                          const std::optional<std::string>& exact_int_literal,
                          std::string method,
                          std::string_view message) {
  CdpGateResult result;
  result.allowed = false;
  result.id_json = id_json;
  result.method = std::move(method);

  base::DictValue error;
  error.Set("code", kJsonRpcMethodNotFound);
  error.Set("message", std::string(message));

  if (exact_int_literal.has_value()) {
    std::string error_json;
    base::JSONWriter::Write(error, &error_json);
    result.refusal_error_json =
        "{\"id\":" + *exact_int_literal + ",\"error\":" + error_json + "}";
  } else {
    base::DictValue root;
    root.Set("id", id_value.Clone());
    root.Set("error", std::move(error));
    base::JSONWriter::Write(root, &result.refusal_error_json);
  }
  return result;
}

std::string_view ExplicitRefusalMessage(std::string_view method,
                                        std::string_view domain) {
  if (domain == "Input") {
    return "Synthetic CDP input is disabled; use AlloyInputSeat";
  }
  if (domain == "Target" || domain == "Browser") {
    return "External target and browser lifecycle methods are disabled in "
           "guest sessions";
  }
  if (domain == "Tracing" || domain == "Profiler" ||
      domain == "HeapProfiler") {
    return "Tracing and profiling are disabled in guest sessions";
  }
  if (method == "Page.setDownloadBehavior" ||
      method == "DOM.setFileInputFiles" || method == "DOM.getFileInfo" ||
      domain == "Storage") {
    return "Host filesystem and download-path overrides are disabled in guest "
           "sessions";
  }
  if (method == "Network.loadNetworkResource") {
    return "Network.loadNetworkResource is disabled in guest sessions";
  }
  if (method == "Page.printToPDF" || method == "Page.startScreencast") {
    return "File-writing Page.printToPDF and Page.startScreencast are "
           "disabled in guest sessions";
  }
  if (method == "Page.close") {
    return "Page.close is disabled in guest sessions; use AlloyGuestView::Close";
  }
  return {};
}

}  // namespace

CdpGateResult EvaluateCdpCommand(std::string_view json) {
  auto parsed = base::JSONReader::ReadDict(json, base::JSON_PARSE_RFC);
  if (!parsed.has_value()) {
    return MakeRefusal("null", base::Value(), std::nullopt, "",
                       "CDP command must be a JSON object");
  }

  std::string id_json = "null";
  base::Value id_value;
  std::optional<std::string> exact_int_literal;
  bool id_valid = true;
  bool id_fits_reply = true;

  if (const base::Value* raw_id = parsed->Find("id")) {
    if (raw_id->is_none()) {
      id_json = "null";
    } else if (raw_id->is_int()) {
      id_json = base::NumberToString(raw_id->GetInt());
      id_value = base::Value(raw_id->GetInt());
    } else if (raw_id->is_string()) {
      if (!base::JSONWriter::Write(*raw_id, &id_json)) {
        id_json = "null";
        id_valid = false;
      } else {
        id_value = base::Value(raw_id->GetString());
      }
    } else if (raw_id->is_double()) {
      const double value = raw_id->GetDouble();
      if (std::isfinite(value) && std::trunc(value) == value &&
          value >= -kMaxSafeJsonInteger && value <= kMaxSafeJsonInteger) {
        exact_int_literal = base::NumberToString(static_cast<int64_t>(value));
        id_json = *exact_int_literal;
        id_fits_reply = base::IsValueInRangeForNumericType<int32_t>(value);
      } else {
        id_valid = false;
      }
    } else {
      id_valid = false;
    }
  }

  std::string method;
  const base::Value* method_val = parsed->Find("method");
  if (method_val && method_val->is_string()) {
    method = method_val->GetString();
  }

  if (!id_valid) {
    return MakeRefusal(id_json, id_value, exact_int_literal, std::move(method),
                       "CDP command id must be an integer, string, or null");
  }

  if (const base::Value* session_id = parsed->Find("sessionId")) {
    if (!session_id->is_string() || !session_id->GetString().empty()) {
      return MakeRefusal(
          id_json, id_value, exact_int_literal, std::move(method),
          "Unexpected sessionId; guest DevTools is scoped to a single private "
          "view");
    }
  }

  if (!method_val || !method_val->is_string() || method.empty()) {
    return MakeRefusal(id_json, id_value, exact_int_literal, std::move(method),
                       "CDP command requires a non-empty string method");
  }

  const size_t dot = method.find('.');
  const std::string_view domain = (dot == std::string_view::npos)
                                      ? std::string_view()
                                      : std::string_view(method).substr(0, dot);

  const std::string_view explicit_refusal =
      ExplicitRefusalMessage(method, domain);
  if (!explicit_refusal.empty()) {
    return MakeRefusal(id_json, id_value, exact_int_literal, std::move(method),
                       explicit_refusal);
  }

  if (dot == std::string::npos || dot == 0 || dot + 1 >= method.size() ||
      method.find('.', dot + 1) != std::string::npos ||
      !IsAllowlistedMethod(method)) {
    return MakeRefusal(id_json, id_value, exact_int_literal, std::move(method),
                       "CDP method is not allowed in guest sessions");
  }

  // Chromium answers such a command without its id, so the app could never
  // match the reply.
  if (!id_fits_reply) {
    return MakeRefusal(id_json, id_value, exact_int_literal, std::move(method),
                       "CDP command id must be a 32-bit integer");
  }

  CdpGateResult allowed;
  allowed.allowed = true;
  allowed.id_json = std::move(id_json);
  allowed.method = std::move(method);
  return allowed;
}

std::vector<std::string_view> GetGuestDevToolsDomainGroups() {
  return std::vector<std::string_view>(kDomainGroups.begin(),
                                       kDomainGroups.end());
}

}  // namespace alloy::guest::devtools
