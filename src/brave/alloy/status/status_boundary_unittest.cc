// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <string>
#include <utility>

#include "base/files/scoped_temp_dir.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/no_destructor.h"
#include "base/run_loop.h"
#include "base/task/single_thread_task_runner.h"
#include "base/test/allow_check_is_test_for_testing.h"
#include "base/test/scoped_run_loop_timeout.h"
#include "brave/alloy/bundled_data.h"
#include "brave/browser/brave_shields/brave_shields_tab_helper.h"
#include "cef/include/alloy/alloy_status.h"
#include "cef/include/cef_api_hash.h"
#include "cef/include/cef_app.h"
#include "cef/include/cef_client.h"
#include "cef/include/cef_command_line.h"
#include "cef/include/cef_request_context_handler.h"
#include "cef/include/cef_values.h"
#include "cef/libcef/browser/browser_host_base.h"
#include "chrome/browser/browser_process.h"
#include "chrome/browser/policy/chrome_browser_policy_connector.h"
#include "chrome/browser/ui/search_engines/search_engine_tab_helper.h"
#include "chrome/browser/ui/tabs/public/tab_features.h"
#include "components/policy/core/common/cloud/device_management_service.h"
#include "components/tabs/public/tab_interface.h"
#include "content/public/browser/network_service_util.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "third_party/widevine/cdm/buildflags.h"

#if BUILDFLAG(ENABLE_WIDEVINE)
#include "brave/browser/widevine/brave_drm_tab_helper.h"
#endif

namespace {

constexpr char kDictionaries[] = "spellcheck.dictionaries";
constexpr auto kProvider = ALLOY_DATA_PROVIDER_SPELLCHECK_DICTIONARY;

class ReadinessObserver final : public AlloyDataReadinessObserver {
 public:
  void OnDataReadinessChanged(CefRefPtr<AlloyDataReadiness> snapshot) override {
    observed = std::move(snapshot);
    ++calls;
    auto dictionary = observed->GetDictionary("fr");
    if (dictionary && dictionary->GetState() == ALLOY_DATA_FAILED && failed)
      failed.Run();
  }

  CefRefPtr<AlloyDataReadiness> observed;
  base::RepeatingClosure failed;
  int calls = 0;

 private:
  IMPLEMENT_REFCOUNTING(ReadinessObserver);
};

void DrainUi() {
  base::RunLoop(base::RunLoop::Type::kNestableTasksAllowed).RunUntilIdle();
}

bool SetDictionary(CefRequestContext& context, const CefString& language) {
  auto dictionaries = CefListValue::Create();
  dictionaries->SetString(0, language);
  auto value = CefValue::Create();
  value->SetList(dictionaries);
  CefString error;
  const bool changed = context.SetPreference(kDictionaries, value, error);
  EXPECT_TRUE(changed) << error.ToString();
  return changed;
}

TEST(RegularStatus, CopiesReadinessAndRetiresPendingObserver) {
  auto context = CefRequestContext::GetGlobalContext();
  ASSERT_TRUE(context);
  auto before = AlloyGetDataReadiness(context);
  ASSERT_TRUE(before);
  auto previous = before->Get(kProvider);
  ASSERT_TRUE(previous);

  CefRefPtr<ReadinessObserver> observer = new ReadinessObserver;
  ASSERT_TRUE(AlloyObserveDataReadiness(context, observer));
  base::ScopedClosureRunner unbind(base::BindOnce(
      [](CefRefPtr<CefRequestContext> owner) {
        EXPECT_TRUE(AlloyObserveDataReadiness(owner, nullptr));
      }, context));

  base::RunLoop failed(base::RunLoop::Type::kNestableTasksAllowed);
  observer->failed = failed.QuitClosure();
  ASSERT_TRUE(SetDictionary(*context, "fr"));
  failed.Run();
  ASSERT_TRUE(observer->observed);
  auto first = observer->observed->Get(kProvider);
  ASSERT_TRUE(first);
  EXPECT_EQ(ALLOY_DATA_FAILED, first->GetState());
  EXPECT_GT(first->GetGeneration(), previous->GetGeneration());
  EXPECT_TRUE(first->GetVersion().empty());

  const auto calls = observer->calls;
  ASSERT_TRUE(SetDictionary(*context, "de"));
  unbind.RunAndReset();
  DrainUi();
  EXPECT_EQ(calls, observer->calls);
  auto after = AlloyGetDataReadiness(context);
  ASSERT_TRUE(after);
  EXPECT_FALSE(after->GetDictionary("fr"));
  EXPECT_TRUE(after->GetDictionary("de"));
  EXPECT_GT(after->Get(kProvider)->GetGeneration(), first->GetGeneration());
  EXPECT_TRUE(observer->observed->GetDictionary("fr"));
  EXPECT_FALSE(observer->observed->GetDictionary("de"));
}

class SharingHandler final : public CefRequestContextHandler {
 private:
  IMPLEMENT_REFCOUNTING(SharingHandler);
};

TEST(RegularStatus, ReadinessRegistrationsBelongToIndividualContextWrappers) {
  auto context = CefRequestContext::GetGlobalContext();
  ASSERT_TRUE(context);
  auto shared = CefRequestContext::CreateContext(context, new SharingHandler);
  ASSERT_TRUE(shared);
  ASSERT_NE(context.get(), shared.get());
  ASSERT_TRUE(shared->IsSame(context));
  ASSERT_TRUE(shared->IsSharingWith(context));
  // The first test can leave a dictionary selected in the global profile.
  ASSERT_TRUE(SetDictionary(*context, "en-US"));
  DrainUi();

  CefRefPtr<ReadinessObserver> first = new ReadinessObserver;
  CefRefPtr<ReadinessObserver> second = new ReadinessObserver;
  ASSERT_TRUE(AlloyObserveDataReadiness(context, first));
  base::ScopedClosureRunner unbind(base::BindOnce(
      [](CefRefPtr<CefRequestContext> owner) {
        EXPECT_TRUE(AlloyObserveDataReadiness(owner, nullptr));
      },
      context));
  ASSERT_TRUE(AlloyObserveDataReadiness(shared, second));
  base::RunLoop failed(base::RunLoop::Type::kNestableTasksAllowed);
  second->failed = failed.QuitClosure();
  ASSERT_TRUE(SetDictionary(*context, "fr"));
  failed.Run();
  second->failed.Reset();
  DrainUi();
  EXPECT_GT(first->calls, 0);
  EXPECT_GT(second->calls, 0);
  const int first_calls = first->calls;
  const int second_calls = second->calls;

  ASSERT_TRUE(SetDictionary(*context, "de"));
  ASSERT_TRUE(AlloyObserveDataReadiness(shared, nullptr));
  DrainUi();
  EXPECT_GT(first->calls, first_calls);
  EXPECT_EQ(second->calls, second_calls);

  ASSERT_TRUE(AlloyObserveDataReadiness(shared, second));
  ASSERT_TRUE(SetDictionary(*context, "en-US"));
  shared = nullptr;
  DrainUi();
  EXPECT_EQ(second->calls, second_calls);
}

TEST(RegularStatus, ExposesCapabilityAndReadOnlyProtection) {
  auto context = CefRequestContext::GetGlobalContext();
  ASSERT_TRUE(context);
  auto devtools = AlloyQueryCapability(ALLOY_CAPABILITY_DEVTOOLS_PROTOCOL);
  ASSERT_TRUE(devtools);
  EXPECT_EQ(ALLOY_CAPABILITY_AVAILABLE, devtools->GetState());
  EXPECT_TRUE(devtools->GetReason().empty());
  auto gpu = AlloyQueryCapability(ALLOY_CAPABILITY_GUEST_GPU_FRAMES);
  ASSERT_TRUE(gpu);
  EXPECT_EQ(ALLOY_CAPABILITY_UNAVAILABLE_ENVIRONMENT, gpu->GetState());
  EXPECT_FALSE(gpu->GetReason().empty());
  auto guest_devtools = AlloyQueryCapability(ALLOY_CAPABILITY_GUEST_DEVTOOLS);
  ASSERT_TRUE(guest_devtools);
  EXPECT_EQ(ALLOY_CAPABILITY_UNAVAILABLE_ENVIRONMENT, guest_devtools->GetState());
  EXPECT_FALSE(guest_devtools->GetReason().empty());
  auto certificates = AlloyQueryCapability(ALLOY_CAPABILITY_GUEST_CERTIFICATES);
  ASSERT_TRUE(certificates);
  EXPECT_EQ(ALLOY_CAPABILITY_UNAVAILABLE_ENVIRONMENT, certificates->GetState());
  EXPECT_FALSE(certificates->GetReason().empty());
  auto regular_gpu = AlloyQueryCapability(ALLOY_CAPABILITY_REGULAR_GPU_FRAMES);
  ASSERT_TRUE(regular_gpu);
  EXPECT_EQ(ALLOY_CAPABILITY_UNAVAILABLE_ENVIRONMENT, regular_gpu->GetState());
  EXPECT_FALSE(regular_gpu->GetReason().empty());

  EXPECT_FALSE(AlloyGetEffectiveProtection(context, "data:text/plain,opaque",
                                            nullptr, nullptr));
  const auto protection = AlloyGetEffectiveProtection(
      context, "https://alloy-status.test", nullptr, nullptr);
  ASSERT_TRUE(protection);
  EXPECT_TRUE(protection->IsShieldsEnabled());
  EXPECT_FALSE(protection->HasActiveCustomFilters());
  EXPECT_EQ(ALLOY_EMBEDDED_SCOPE_NONE, protection->GetEmbeddedStateScope());

  const CefString origin("https://alloy-status.test");
  context->SetContentSetting(origin, origin, CEF_CONTENT_SETTING_TYPE_COOKIES,
                             CEF_CONTENT_SETTING_VALUE_BLOCK);
  auto blocked = AlloyGetEffectiveProtection(context, origin, nullptr, nullptr);
  ASSERT_TRUE(blocked);
  EXPECT_EQ(ALLOY_COOKIE_BLOCK, blocked->GetCookieBlocking());
  EXPECT_NE(ALLOY_COOKIE_BLOCK, protection->GetCookieBlocking());
  context->SetContentSetting(origin, origin, CEF_CONTENT_SETTING_TYPE_COOKIES,
                             CEF_CONTENT_SETTING_VALUE_DEFAULT);
}

// What the browser process' callback found, before it changed anything.
struct StartupSwitches {
  bool brave_defaults = false;
  std::string disabled_features;
};
StartupSwitches& SwitchesBeforeApp() {
  static base::NoDestructor<StartupSwitches> switches;
  return *switches;
}
constexpr char kAppLsoUrl[] = "https://app-choice.invalid";

// Runs in a fully started browser: the app's choices are the last word over
// Brave's and CEF's default switches, and feature lists are merged.
TEST(StartupSwitchesTest, AppChoicesSurviveBraveDefaults) {
  auto final_line = CefCommandLine::GetGlobalCommandLine();
  ASSERT_TRUE(final_line);
  ASSERT_TRUE(SwitchesBeforeApp().brave_defaults);
  ASSERT_FALSE(SwitchesBeforeApp().disabled_features.empty());
  EXPECT_EQ(kAppLsoUrl, final_line->GetSwitchValue("lso-url").ToString());
  EXPECT_FALSE(final_line->HasSwitch("enable-dom-distiller"));
  EXPECT_TRUE(final_line->HasSwitch("disable-domain-reliability"));
  const std::string enabled =
      final_line->GetSwitchValue("enable-features").ToString();
  EXPECT_NE(std::string::npos, enabled.find("AlloyAppEnabledFeature")) << enabled;
  const std::string disabled =
      final_line->GetSwitchValue("disable-features").ToString();
  EXPECT_NE(std::string::npos,
            disabled.find(SwitchesBeforeApp().disabled_features +
                          ",AlloyAppDisabledFeature"))
      << disabled;
}

class WindowlessClient final : public CefClient,
                               public CefRenderHandler,
                               public CefLifeSpanHandler {
 public:
  CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  void GetViewRect(CefRefPtr<CefBrowser>, CefRect& rect) override {
    rect = CefRect(0, 0, 320, 240);
  }
  void OnPaint(CefRefPtr<CefBrowser>, PaintElementType, const RectList&,
               const void*, int, int) override {}
  void OnBeforeClose(CefRefPtr<CefBrowser>) override { closed.Quit(); }

  base::RunLoop closed{base::RunLoop::Type::kNestableTasksAllowed};

 private:
  IMPLEMENT_REFCOUNTING(WindowlessClient);
};

// Chromium reads the name of the Wi-Fi network at start since 160, for reports
// that Alloy does not send.
TEST(StartupLookups, NameOfTheNetworkIsNotRead) {
  auto* reports =
      g_browser_process->browser_policy_connector()->device_management_service();
  ASSERT_TRUE(reports);
  EXPECT_FALSE(reports->network_name_cache());
}

// Chromium shares its tab helpers with Alloy-style browsers since 158. The ones
// that contact servers, change per-site state or record metrics must stay out.
TEST(AlloyStyleTab, HasNoChromeWindowHelpers) {
  CefRefPtr<WindowlessClient> client = new WindowlessClient();
  CefWindowInfo window;
  window.SetAsWindowless(0);
  auto browser = CefBrowserHost::CreateBrowserSync(
      window, client, "about:blank", CefBrowserSettings(), nullptr,
      CefRequestContext::GetGlobalContext());
  ASSERT_TRUE(browser);
  auto host = CefBrowserHostBase::FromBrowser(browser);
  ASSERT_TRUE(host && host->GetWebContents());
  auto* tab = tabs::TabInterface::MaybeGetFromContents(host->GetWebContents());
  EXPECT_TRUE(tab);
  if (tab) {
    EXPECT_FALSE(tab->GetBrowserWindowInterface());
    EXPECT_TRUE(tab->GetTabFeatures());
    EXPECT_FALSE(tab->GetTabFeatures() &&
                 tab->GetTabFeatures()->HasChromeWindowHelpersForTesting());
    EXPECT_TRUE(SearchEngineTabHelper::From(tab));
    // Brave creates these only for Chrome windows since 160; Alloy adds them.
    EXPECT_TRUE(brave_shields::BraveShieldsTabHelper::From(tab));
#if BUILDFLAG(ENABLE_WIDEVINE)
    EXPECT_TRUE(BraveDrmTabHelper::From(tab));
#endif
  }
  browser->GetHost()->CloseBrowser(true);
  client->closed.Run();
}

class TestApp final : public CefApp, public CefBrowserProcessHandler {
 public:
  explicit TestApp(const base::FilePath& data) : data_(data.value()) {}

  CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override {
    return this;
  }

  void OnBeforeCommandLineProcessing(
      const CefString& process_type,
      CefRefPtr<CefCommandLine> command_line) override {
    if (!process_type.empty())
      return;
    command_line->AppendSwitchWithValue(alloy::kDataDirectorySwitch, data_);
    auto& before = SwitchesBeforeApp();
    before.brave_defaults = command_line->HasSwitch("lso-url") &&
                            command_line->HasSwitch("enable-dom-distiller") &&
                            command_line->HasSwitch("disable-domain-reliability");
    before.disabled_features =
        command_line->GetSwitchValue("disable-features").ToString();
    command_line->AppendSwitchWithValue("lso-url", kAppLsoUrl);
    command_line->RemoveSwitch("enable-dom-distiller");
    command_line->AppendSwitchWithValue("enable-features",
                                        "AlloyAppEnabledFeature");
    command_line->AppendSwitchWithValue(
        "disable-features",
        before.disabled_features + ",AlloyAppDisabledFeature");
  }

  void OnContextInitialized() override {
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&TestApp::Run, this));
  }

  int result = 1;

 private:
  void Run() {
    base::test::ScopedRunLoopTimeout deadline(FROM_HERE, base::Seconds(45));
    result = RUN_ALL_TESTS();
    CefQuitMessageLoop();
  }

  const CefString data_;
  IMPLEMENT_REFCOUNTING(TestApp);
};

}  // namespace

int main(int argc, char** argv) {
  CefMainArgs args(argc, argv);
  if (!cef_api_hash(CEF_EXPERIMENTAL, 0))
    return 1;
  const int child = CefExecuteProcess(args, nullptr, nullptr);
  if (child >= 0)
    return child;
  testing::InitGoogleTest(&argc, argv);
  base::test::AllowCheckIsTestForTesting();
  content::ForceInProcessNetworkService();
  base::ScopedTempDir profile;
  base::ScopedTempDir data;
  if (!profile.CreateUniqueTempDir() || !data.CreateUniqueTempDir())
    return 1;
  CefSettings settings;
  settings.no_sandbox = true;
  settings.windowless_rendering_enabled = true;
  CefString(&settings.root_cache_path) = profile.GetPath().value();
  CefString(&settings.cache_path) = profile.GetPath().value();
  CefRefPtr<TestApp> app = new TestApp(data.GetPath());
  if (!CefInitialize(CefMainArgs(argc, argv), settings, app, nullptr))
    return 1;
  CefRunMessageLoop();
  CefShutdown();
  return app->result;
}
