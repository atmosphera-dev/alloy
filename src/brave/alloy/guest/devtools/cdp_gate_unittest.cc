// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/devtools/cdp_gate.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/json/json_reader.h"
#include "base/strings/strcat.h"
#include "base/values.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::devtools {
namespace {

void ExpectRefusedWithCode(const CdpGateResult& result,
                           std::string_view expected_id_json,
                           std::string_view message_substring) {
  EXPECT_FALSE(result.allowed);
  EXPECT_EQ(result.id_json, expected_id_json);
  ASSERT_FALSE(result.refusal_error_json.empty());

  auto parsed = base::JSONReader::ReadDict(result.refusal_error_json,
                                           base::JSON_PARSE_RFC);
  ASSERT_TRUE(parsed.has_value())
      << "Refusal is not valid JSON: " << result.refusal_error_json;

  const base::DictValue* error = parsed->FindDict("error");
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->FindInt("code"), -32601);

  const std::string* message = error->FindString("message");
  ASSERT_NE(message, nullptr);
  EXPECT_FALSE(message->empty());
  if (!message_substring.empty()) {
    EXPECT_NE(message->find(message_substring), std::string::npos)
        << "Expected substring '" << message_substring << "' in '" << *message
        << "'";
  }

  auto expected_id =
      base::JSONReader::Read(expected_id_json, base::JSON_PARSE_RFC);
  ASSERT_TRUE(expected_id.has_value());
  const base::Value* actual_id = parsed->Find("id");
  ASSERT_NE(actual_id, nullptr);
  EXPECT_EQ(*actual_id, *expected_id);
}

TEST(CdpGateTest, DomainGroupsMatchContract) {
  const std::vector<std::string_view> expected = {
      "Runtime", "Log",   "DOM", "CSS",         "Page",
      "Network", "Fetch", "IO",  "Performance", "Emulation",
  };
  EXPECT_EQ(GetGuestDevToolsDomainGroups(), expected);
}

TEST(CdpGateTest, AllowsRepresentativeMethodsAcrossAllAllowedDomains) {
  const std::vector<std::string_view> allowed_methods = {
      "Runtime.enable",
      "Runtime.evaluate",
      "Runtime.getProperties",
      "Log.enable",
      "Log.clear",
      "Log.startViolationsReport",
      "DOM.enable",
      "DOM.getDocument",
      "DOM.querySelector",
      "DOM.getBoxModel",
      "CSS.enable",
      "CSS.getComputedStyleForNode",
      "CSS.setStyleTexts",
      "Page.enable",
      "Page.getFrameTree",
      "Page.navigate",
      "Page.reload",
      "Page.stopLoading",
      "Page.captureScreenshot",
      "Page.setDocumentContent",
      "Page.setLifecycleEventsEnabled",
      "Network.enable",
      "Network.disable",
      "Network.getResponseBody",
      "Network.setExtraHTTPHeaders",
      "Network.setCacheDisabled",
      "Network.emulateNetworkConditions",
      "Fetch.enable",
      "Fetch.continueRequest",
      "Fetch.fulfillRequest",
      "Fetch.failRequest",
      "IO.read",
      "IO.close",
      "Performance.enable",
      "Performance.disable",
      "Performance.getMetrics",
      "Performance.setTimeDomain",
      "Emulation.setDeviceMetricsOverride",
      "Emulation.setEmulatedMedia",
      "Emulation.setTimezoneOverride",
      "Emulation.setLocaleOverride",
      "Emulation.setUserAgentOverride",
      "Emulation.setEmulatedVisionDeficiency",
  };

  for (size_t i = 0; i < allowed_methods.size(); ++i) {
    const std::string cmd = R"({"id":)" + std::to_string(i + 1) +
                            R"(,"method":")" + std::string(allowed_methods[i]) +
                            R"(","params":{}})";
    const CdpGateResult result = EvaluateCdpCommand(cmd);
    EXPECT_TRUE(result.allowed) << "Expected allowed: " << allowed_methods[i];
    EXPECT_EQ(result.method, allowed_methods[i]);
    EXPECT_EQ(result.id_json, std::to_string(i + 1));
    EXPECT_TRUE(result.refusal_error_json.empty());
  }
}

TEST(CdpGateTest, AllowsAnEmptyOrNullSessionId) {
  const CdpGateResult empty_session = EvaluateCdpCommand(
      R"({"id":7,"method":"Runtime.evaluate","sessionId":""})");
  EXPECT_TRUE(empty_session.allowed);
  EXPECT_EQ(empty_session.id_json, "7");
  EXPECT_EQ(empty_session.method, "Runtime.evaluate");

  const CdpGateResult null_session = EvaluateCdpCommand(
      R"({"id":19,"method":"Runtime.evaluate","sessionId":null})");
  EXPECT_TRUE(null_session.allowed);
  EXPECT_EQ(null_session.command_json,
            R"({"id":19,"method":"Runtime.evaluate"})");
}

TEST(CdpGateTest, RebuildsTheCommandFromWhatItChecked) {
  const std::vector<std::pair<std::string_view, std::string_view>> cases = {
      {R"({"id":1,"method":"Page.enable"})",
       R"({"id":1,"method":"Page.enable"})"},
      {R"({"params":{},"method":"Page.enable","id":7.0})",
       R"({"id":7,"method":"Page.enable","params":{}})"},
      {R"({"id":1,"method":"Page.close","method":"Page.enable"})",
       R"({"id":1,"method":"Page.enable"})"},
      {R"({"id":1,"\u006dethod":"Page.enable","sessionId":""})",
       R"({"id":1,"method":"Page.enable"})"},
      {R"({"id":1,"method":"Page.navigate","params":{"url":"a","url":"b"}})",
       R"({"id":1,"method":"Page.navigate","params":{"url":"b"}})"},
      {R"({"id":1,"method":"Page.enable","params":)"
       R"({"a":[1,-2.5,true,null,"\n\u0000\u00e9"]}})",
       "{\"id\":1,\"method\":\"Page.enable\",\"params\":"
       "{\"a\":[1,-2.5,true,null,\"\\n\\u0000\u00e9\"]}}"},
  };
  for (const auto& [sent, rebuilt] : cases) {
    const CdpGateResult result = EvaluateCdpCommand(sent);
    EXPECT_TRUE(result.allowed) << sent;
    EXPECT_EQ(result.command_json, rebuilt);
  }
  EXPECT_TRUE(EvaluateCdpCommand(R"({"id":1,"method":"Page.close"})")
                  .command_json.empty());
}

TEST(CdpGateTest, RefusesOtherKeysAndParamsThatAreNotAnObject) {
  for (std::string_view extra :
       {R"("jsonrpc":"2.0")", R"("Method":"Page.enable")", R"("":0)"}) {
    ExpectRefusedWithCode(
        EvaluateCdpCommand(base::StrCat(
            {R"({"id":3,"method":"Page.enable",)", extra, "}"})),
        "3", "only id, method and params");
  }
  for (std::string_view params : {"null", "[]", "1", R"("{}")"}) {
    ExpectRefusedWithCode(
        EvaluateCdpCommand(base::StrCat(
            {R"({"id":3,"method":"Page.enable","params":)", params, "}"})),
        "3", "params must be an object");
  }
}

TEST(CdpGateTest, RefusesEveryIdChromiumWouldNotAccept) {
  constexpr std::string_view kNoId = R"({"method":"Runtime.enable"})";
  ExpectRefusedWithCode(EvaluateCdpCommand(kNoId), "null", "32-bit");
  const std::vector<std::pair<std::string_view, std::string_view>> cases = {
      {"null", "null"},
      {R"("1")", R"("1")"},
      {R"("a\"b")", R"("a\"b")"},
      {"1.5", "1.5"},
      {"true", "true"},
      {"[1]", "[1]"},
      {"{}", "{}"},
      {"2147483648", "2147483648"},
      {"-2147483649", "-2147483649"},
      {"9007199254740991", "9007199254740991"},
      // Beyond what the parser keeps exactly, a repeated id could be wrong.
      {"9007199254740993", "null"},
  };
  for (const auto& [id, repeated] : cases) {
    ExpectRefusedWithCode(
        EvaluateCdpCommand(
            base::StrCat({R"({"id":)", id, R"(,"method":"Runtime.enable"})"})),
        repeated, "32-bit");
  }
  for (std::string_view id : {"2147483647", "-2147483648", "0"}) {
    const CdpGateResult result = EvaluateCdpCommand(
        base::StrCat({R"({"id":)", id, R"(,"method":"Runtime.enable"})"}));
    EXPECT_TRUE(result.allowed) << id;
    EXPECT_EQ(result.id_json, id);
  }
}

TEST(CdpGateTest, RefusesSyntheticInput) {
  for (std::string_view method : {
           "Input.dispatchMouseEvent",
           "Input.dispatchKeyEvent",
           "Input.insertText",
       }) {
    const std::string cmd =
        R"({"id":10,"method":")" + std::string(method) + R"("})";
    const CdpGateResult result = EvaluateCdpCommand(cmd);
    EXPECT_EQ(result.method, method);
    ExpectRefusedWithCode(result, "10", "AlloyInputSeat");
  }
}

TEST(CdpGateTest, RefusesExternalTargetAndBrowserLifecycle) {
  for (std::string_view method : {
           "Target.createTarget",
           "Target.createBrowserContext",
           "Target.attachToTarget",
           "Browser.close",
           "Browser.setDownloadBehavior",
       }) {
    const std::string cmd =
        R"({"id":11,"method":")" + std::string(method) + R"("})";
    const CdpGateResult result = EvaluateCdpCommand(cmd);
    EXPECT_EQ(result.method, method);
    ExpectRefusedWithCode(result, "11",
                          "External target and browser lifecycle");
  }
}

TEST(CdpGateTest, RefusesTracingAndProfiling) {
  for (std::string_view method : {
           "Tracing.start",
           "Profiler.start",
           "HeapProfiler.takeHeapSnapshot",
       }) {
    const std::string cmd =
        R"({"id":12,"method":")" + std::string(method) + R"("})";
    const CdpGateResult result = EvaluateCdpCommand(cmd);
    EXPECT_EQ(result.method, method);
    ExpectRefusedWithCode(result, "12", "Tracing and profiling");
  }
}

TEST(CdpGateTest, RefusesHostFilesystemDownloadAndStorageOverrides) {
  for (std::string_view method : {
           "Page.setDownloadBehavior",
           "DOM.setFileInputFiles",
           "Storage.getCookies",
           "Storage.setSharedStorageEntry",
       }) {
    const std::string cmd =
        R"({"id":13,"method":")" + std::string(method) + R"("})";
    const CdpGateResult result = EvaluateCdpCommand(cmd);
    EXPECT_EQ(result.method, method);
    ExpectRefusedWithCode(result, "13", "Host filesystem and download-path");
  }
}

TEST(CdpGateTest, RefusesFileWritingPageMethodsAndLoadNetworkResource) {
  const CdpGateResult load_resource = EvaluateCdpCommand(
      R"({"id":14,"method":"Network.loadNetworkResource"})");
  EXPECT_EQ(load_resource.method, "Network.loadNetworkResource");
  ExpectRefusedWithCode(load_resource, "14", "Network.loadNetworkResource");

  for (std::string_view method : {
           "Page.printToPDF",
           "Page.startScreencast",
           "Page.close",
           "DOM.getFileInfo",
       }) {
    const std::string cmd =
        R"({"id":15,"method":")" + std::string(method) + R"("})";
    const CdpGateResult result = EvaluateCdpCommand(cmd);
    EXPECT_EQ(result.method, method);
    ExpectRefusedWithCode(result, "15", "disabled");
  }
}

// Chromium refuses these to every client that it does not trust.
TEST(CdpGateTest, RefusesWhatChromiumKeepsForTrustedClients) {
  for (std::string_view method : {
           "Runtime.getHeapUsage",
           "Runtime.getIsolateId",
           "Runtime.terminateExecution",
       }) {
    const std::string cmd =
        R"({"id":21,"method":")" + std::string(method) + R"("})";
    const CdpGateResult result = EvaluateCdpCommand(cmd);
    EXPECT_EQ(result.method, method);
    ExpectRefusedWithCode(result, "21", "trusted DevTools clients only");
  }
}

TEST(CdpGateTest, DefaultDeniesUnlistedAndMalformedMethodNames) {
  for (std::string_view method : {
           "Custom.doThing",
           "Runtime.nonExistentMethod",
           "IO.resolveBlob",
           "NoDotSeparator",
           "Page.",
           ".enable",
           "Page.extra.dot",
       }) {
    const std::string cmd =
        R"({"id":16,"method":")" + std::string(method) + R"("})";
    const CdpGateResult result = EvaluateCdpCommand(cmd);
    EXPECT_EQ(result.method, method);
    ExpectRefusedWithCode(result, "16", "not allowed");
  }
}

TEST(CdpGateTest, RefusesUnexpectedSessionId) {
  ExpectRefusedWithCode(
      EvaluateCdpCommand(
          R"({"id":17,"method":"Runtime.evaluate","sessionId":"child-1"})"),
      "17", "sessionId");
  ExpectRefusedWithCode(
      EvaluateCdpCommand(
          R"({"id":18,"method":"Runtime.evaluate","sessionId":42})"),
      "18", "sessionId");
}

TEST(CdpGateTest, RefusesMalformedJsonAndMissingOrBadMethod) {
  for (std::string_view raw : {
           "",
           "{not-json",
           "[]",
           "\"hello\"",
           "123",
           "null",
           "true",
       }) {
    ExpectRefusedWithCode(EvaluateCdpCommand(raw), "null", "JSON object");
  }

  for (std::string_view raw : {
           R"({"id":20})",
           R"({"id":20,"method":123})",
           R"({"id":20,"method":null})",
           R"({"id":20,"method":""})",
       }) {
    ExpectRefusedWithCode(EvaluateCdpCommand(raw), "20", "method");
  }
}

TEST(CdpGateTest, PreservesRawJsonIdTypesOnRefusal) {
  ExpectRefusedWithCode(
      EvaluateCdpCommand(R"({"id":0,"method":"Input.dispatchKeyEvent"})"), "0",
      "AlloyInputSeat");
  ExpectRefusedWithCode(
      EvaluateCdpCommand(R"({"id":-7,"method":"Input.dispatchKeyEvent"})"),
      "-7", "AlloyInputSeat");
  ExpectRefusedWithCode(
      EvaluateCdpCommand(
          R"({"id":"req-1","method":"Input.dispatchKeyEvent"})"),
      R"("req-1")", "AlloyInputSeat");
  ExpectRefusedWithCode(
      EvaluateCdpCommand(
          R"({"id":"a\"b\\c","method":"Input.dispatchKeyEvent"})"),
      R"("a\"b\\c")", "AlloyInputSeat");
  ExpectRefusedWithCode(
      EvaluateCdpCommand(R"({"id":null,"method":"Input.dispatchKeyEvent"})"),
      "null", "AlloyInputSeat");
  ExpectRefusedWithCode(
      EvaluateCdpCommand(
          R"({"id":9007199254740991,"method":"Input.dispatchKeyEvent"})"),
      "9007199254740991", "AlloyInputSeat");
  ExpectRefusedWithCode(
      EvaluateCdpCommand(R"({"method":"Input.dispatchKeyEvent"})"), "null",
      "AlloyInputSeat");
}

}  // namespace
}  // namespace alloy::guest::devtools
