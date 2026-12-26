// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/status/capabilities.h"

#include "build/build_config.h"
#include "components/spellcheck/spellcheck_buildflags.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::status {
namespace {

TEST(CapabilityTest, RequiresProtectedPreparedAndSeparateGpuEvidence) {
  GuestStartupEvidence evidence;
  const auto query = [&](Capability capability) {
    return ResolveCapability(capability, false, evidence.Read(), {}).state;
  };
  constexpr auto guest = Capability::kGuestMode;
  constexpr auto gpu = Capability::kGuestGpuFrames;
#if BUILDFLAG(IS_LINUX)
  EXPECT_EQ(query(guest), CapabilityState::kUnavailableEnvironment);
  evidence.RecordPrepared(false, true);
  EXPECT_EQ(query(guest), CapabilityState::kUnavailableEnvironment);
  EXPECT_EQ(query(gpu), CapabilityState::kUnavailableEnvironment);
  evidence.RecordPrepared(true, std::nullopt);
  EXPECT_EQ(query(guest), CapabilityState::kAvailable);
  EXPECT_EQ(query(gpu), CapabilityState::kUnavailableEnvironment);
  evidence.RecordPrepared(true, true);
  evidence.RecordPrepared(true, std::nullopt);
  EXPECT_EQ(query(gpu), CapabilityState::kAvailable);
  evidence.RecordPrepared(true, false);
  EXPECT_EQ(query(gpu), CapabilityState::kUnavailableEnvironment);
  evidence.RecordHostRefusal();
  EXPECT_EQ(query(guest), CapabilityState::kUnavailableEnvironment);
#else
  EXPECT_EQ(query(guest), CapabilityState::kCompiledOut);
  EXPECT_EQ(query(gpu), CapabilityState::kCompiledOut);
#endif
}

class GuestAdmissionTest : public testing::TestWithParam<Capability> {};
INSTANTIATE_TEST_SUITE_P(All,
                         GuestAdmissionTest,
                         testing::Values(Capability::kGuestDevTools,
                                         Capability::kGuestCertificates));

TEST_P(GuestAdmissionTest, CapabilityFollowsGuestAdmission) {
  GuestStartupEvidence evidence;
  const auto query = [&](bool guest_runtime) {
    return ResolveCapability(GetParam(), guest_runtime,
                             evidence.Read(), {})
        .state;
  };
#if BUILDFLAG(IS_LINUX)
  EXPECT_EQ(query(false), CapabilityState::kUnavailableEnvironment);
  evidence.RecordPrepared(true, std::nullopt);
  EXPECT_EQ(query(false), CapabilityState::kAvailable);
  EXPECT_EQ(query(true), CapabilityState::kUnsupportedComposition);
  evidence.RecordHostRefusal();
  EXPECT_EQ(query(false), CapabilityState::kUnavailableEnvironment);
#else
  EXPECT_EQ(query(false), CapabilityState::kCompiledOut);
#endif
}

TEST(CapabilityTest, ReportsUnsupportedGuestComposition) {
  for (auto capability : {Capability::kDevToolsProtocol,
                          Capability::kEncryptedProfiles}) {
    EXPECT_EQ(ResolveCapability(capability, true, {}, {}).state,
              CapabilityState::kUnsupportedComposition);
    EXPECT_EQ(ResolveCapability(capability, false, {}, {}).state,
              CapabilityState::kAvailable);
  }
  EXPECT_EQ(QueryCapability(Capability::kDevToolsProtocol, {}).state,
            CapabilityState::kAvailable);
}

TEST(CapabilityTest, ReportsRegularGpuFramesAvailabilityAndReasons) {
  const auto query = [](bool guest_runtime, RegularGpuEvidence evidence) {
    return ResolveCapability(Capability::kRegularGpuFrames, guest_runtime, {},
                             {}, evidence);
  };
#if BUILDFLAG(IS_LINUX)
  const RegularGpuEvidence ready{true, "/dev/dri/renderD128", true, true};
  EXPECT_EQ(query(true, ready).state,
            CapabilityState::kUnsupportedComposition);
  EXPECT_EQ(query(false, ready).state, CapabilityState::kAvailable);
  EXPECT_STREQ(query(false, ready).reason, "");

  auto no_headless = ready;
  no_headless.headless_ozone = false;
  auto res = query(false, no_headless);
  EXPECT_EQ(res.state, CapabilityState::kUnavailableEnvironment);
  EXPECT_STRNE(res.reason, "");

  auto no_node = ready;
  no_node.render_node.clear();
  res = query(false, no_node);
  EXPECT_EQ(res.state, CapabilityState::kUnavailableEnvironment);
  EXPECT_STRNE(res.reason, "");

  auto bad_node = ready;
  bad_node.render_node = "/dev/dri/card0";
  res = query(false, bad_node);
  EXPECT_EQ(res.state, CapabilityState::kUnavailableEnvironment);
  EXPECT_STRNE(res.reason, "");

  auto no_init = ready;
  no_init.engine_initialized = false;
  res = query(false, no_init);
  EXPECT_EQ(res.state, CapabilityState::kUnavailableEnvironment);
  EXPECT_STREQ(res.reason, "browser engine is not initialized");

  auto no_gpu = ready;
  no_gpu.gpu_compositing_active = false;
  res = query(false, no_gpu);
  EXPECT_EQ(res.state, CapabilityState::kUnavailableEnvironment);
  EXPECT_STRNE(res.reason, "");

  auto bad_copier = ready;
  bad_copier.copier_ready = false;
  res = query(false, bad_copier);
  EXPECT_EQ(res.state, CapabilityState::kUnavailableEnvironment);
  EXPECT_STRNE(res.reason, "");
#else
  EXPECT_EQ(query(false, {}).state, CapabilityState::kCompiledOut);
#endif
}

TEST(CapabilityTest, UsesAcceptedProviderData) {
  DataReadiness data;
  data.SetDirectoryState(DirectoryState::kAccepted);
  const auto query = [&](Capability capability) {
    return ResolveCapability(capability, false, {}, data.GetSnapshot()).state;
  };
  auto generation = data.BeginLoad(DataProvider::kAdblockDefaultResources);
  ASSERT_TRUE(generation);
  data.CompleteLoad(DataProvider::kAdblockDefaultResources, *generation, true);
  EXPECT_EQ(query(Capability::kAdblockShield), CapabilityState::kDataNotReady);
  generation = data.BeginLoad(DataProvider::kAdblockFilters);
  ASSERT_TRUE(generation);
  data.CompleteLoad(DataProvider::kAdblockFilters, *generation, true);
  EXPECT_EQ(query(Capability::kAdblockShield), CapabilityState::kAvailable);
#if BUILDFLAG(ENABLE_SPELLCHECK) && BUILDFLAG(USE_RENDERER_SPELLCHECKER)
  EXPECT_EQ(query(Capability::kSpellcheck), CapabilityState::kDataNotReady);
  data.SetSpellcheckDictionaries({{"en-US", {DataState::kReady, 1, {}}}});
  EXPECT_EQ(query(Capability::kSpellcheck), CapabilityState::kAvailable);
#else
  EXPECT_EQ(query(Capability::kSpellcheck), CapabilityState::kCompiledOut);
#endif
}

}  // namespace
}  // namespace alloy::status
