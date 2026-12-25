// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <utility>

#include "base/files/scoped_temp_dir.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/run_loop.h"
#include "base/task/single_thread_task_runner.h"
#include "base/test/allow_check_is_test_for_testing.h"
#include "base/test/scoped_run_loop_timeout.h"
#include "brave/alloy/bundled_data.h"
#include "cef/include/alloy/alloy_status.h"
#include "cef/include/cef_api_hash.h"
#include "cef/include/cef_app.h"
#include "cef/include/cef_command_line.h"
#include "cef/include/cef_request_context_handler.h"
#include "cef/include/cef_values.h"
#include "content/public/browser/network_service_util.h"
#include "testing/gtest/include/gtest/gtest.h"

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

class TestApp final : public CefApp, public CefBrowserProcessHandler {
 public:
  explicit TestApp(const base::FilePath& data) : data_(data.value()) {}

  CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override {
    return this;
  }

  void OnBeforeCommandLineProcessing(
      const CefString& process_type,
      CefRefPtr<CefCommandLine> command_line) override {
    if (process_type.empty())
      command_line->AppendSwitchWithValue(alloy::kDataDirectorySwitch, data_);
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
