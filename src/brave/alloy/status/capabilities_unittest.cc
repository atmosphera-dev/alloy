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
