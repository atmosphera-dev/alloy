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
#include "base/strings/strcat.h"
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
// Page.printToPDF, Page.startScreencast, Page.close,
// Network.loadNetworkResource, and what Chromium keeps for trusted clients:
// Runtime.getHeapUsage, Runtime.getIsolateId and Runtime.terminateExecution.
// IO allows read/close only.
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

// Chromium accepts only signed 32-bit integer ids.
std::optional<int> CommandId(const base::Value* id) {
  if (id && id->is_int()) {
    return id->GetInt();
  }
  // An integer can also be written as 7.0 or 7e0.
  if (id && id->is_double() &&
      base::IsValueInRangeForNumericType<int>(id->GetDouble()) &&
      std::trunc(id->GetDouble()) == id->GetDouble()) {
    return static_cast<int>(id->GetDouble());
  }
  return std::nullopt;
}

// The given id as JSON. Null when it's missing, or an integer too large for
// the parser to have kept exactly.
std::string IdForReply(const base::Value* id) {
  if (!id) {
    return "null";
  }
  if (id->is_double() && std::trunc(id->GetDouble()) == id->GetDouble()) {
    return std::abs(id->GetDouble()) <= kMaxSafeJsonInteger
               ? base::NumberToString(static_cast<int64_t>(id->GetDouble()))
               : "null";
  }
  std::string json;
  return base::JSONWriter::Write(*id, &json) ? json : "null";
}

CdpGateResult MakeRefusal(std::string id_json,
                          std::string method,
                          std::string_view message) {
  base::DictValue error;
  error.Set("code", kJsonRpcMethodNotFound);
  error.Set("message", message);
  std::string error_json;
  base::JSONWriter::Write(error, &error_json);

  CdpGateResult result;
  result.refusal_error_json =
      base::StrCat({"{\"id\":", id_json, ",\"error\":", error_json, "}"});
  result.id_json = std::move(id_json);
  result.method = std::move(method);
  return result;
}

// Why a command with these top-level keys can't be sent, or empty.
std::string_view TopLevelRefusalMessage(const base::DictValue& command) {
  for (const auto [key, value] : command) {
    if (key == "sessionId") {
      if (!value.is_none() &&
          !(value.is_string() && value.GetString().empty())) {
        return "Unexpected sessionId; guest DevTools is scoped to a single "
               "private view";
      }
    } else if (key == "params") {
      if (!value.is_dict()) {
        return "CDP command params must be an object";
      }
    } else if (key != "id" && key != "method") {
      return "CDP command accepts only id, method and params";
    }
  }
  return {};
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
  if (method == "Runtime.getHeapUsage" || method == "Runtime.getIsolateId" ||
      method == "Runtime.terminateExecution") {
    return "Chromium allows this method to trusted DevTools clients only; a "
           "guest channel is not one";
  }
  if (method == "Page.close") {
    return "Page.close is disabled in guest sessions; use AlloyGuestView::Close";
  }
  return {};
}

// Why |method| isn't allowed, or empty when it is.
std::string_view MethodRefusalMessage(std::string_view method) {
  const size_t dot = method.find('.');
  const std::string_view explicit_refusal = ExplicitRefusalMessage(
      method, method.substr(0, dot == std::string_view::npos ? 0 : dot));
  if (!explicit_refusal.empty()) {
    return explicit_refusal;
  }
  return IsAllowlistedMethod(method)
             ? std::string_view()
             : "CDP method is not allowed in guest sessions";
}

}  // namespace

CdpGateResult EvaluateCdpCommand(std::string_view json) {
  auto parsed = base::JSONReader::ReadDict(json, base::JSON_PARSE_RFC);
  if (!parsed.has_value()) {
    return MakeRefusal("null", "", "CDP command must be a JSON object");
  }

  const base::Value* raw_id = parsed->Find("id");
  const std::optional<int> id = CommandId(raw_id);
  std::string id_json = IdForReply(raw_id);
  std::string method;
  if (const std::string* value = parsed->FindString("method")) {
    method = *value;
  }

  std::string_view refusal = TopLevelRefusalMessage(*parsed);
  if (refusal.empty() && method.empty()) {
    refusal = "CDP command requires a non-empty string method";
  }
  if (refusal.empty()) {
    refusal = MethodRefusalMessage(method);
  }
  if (refusal.empty() && !id) {
    refusal = "CDP command id must be a 32-bit integer";
  }
  if (!refusal.empty()) {
    return MakeRefusal(std::move(id_json), std::move(method), refusal);
  }

  // Commands can carry whole request bodies: params move, they aren't copied.
  base::DictValue command;
  command.Set("id", *id);
  command.Set("method", method);
  if (base::Value* params = parsed->Find("params")) {
    command.Set("params", std::move(*params));
  }
  parsed.reset();
  CdpGateResult result;
  if (!base::JSONWriter::Write(command, &result.command_json)) {
    return MakeRefusal(std::move(id_json), std::move(method),
                       "CDP command can't be represented as JSON");
  }
  result.allowed = true;
  result.id_json = std::move(id_json);
  result.method = std::move(method);
  return result;
}

std::vector<std::string_view> GetGuestDevToolsDomainGroups() {
  return std::vector<std::string_view>(kDomainGroups.begin(),
                                       kDomainGroups.end());
}

}  // namespace alloy::guest::devtools
