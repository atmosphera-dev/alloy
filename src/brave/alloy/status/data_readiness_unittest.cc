// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/status/data_readiness.h"

#include <utility>
#include <vector>

#include "base/test/task_environment.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::status {
namespace {

TEST(SpellcheckReadinessTest, PublishesCurrentDictionariesIndependently) {
  constexpr auto provider = DataProvider::kSpellcheckDictionary;
  const ProviderReadiness loading{DataState::kLoading, 1, {}};
  const ProviderReadiness ready{DataState::kReady, 1, {}};
  const ProviderReadiness failed{DataState::kFailed, 1, {}};
  DataReadiness first;
  DataReadiness second;
  first.SetDirectoryState(DirectoryState::kAccepted);
  second.SetDirectoryState(DirectoryState::kAccepted);
  first.SetSpellcheckDictionaries({{"en-US", ready}, {"de", loading}});
  second.SetSpellcheckDictionaries({{"en-US", failed}});
  auto snapshot = first.GetSnapshot();
  EXPECT_EQ(snapshot.dictionaries.count("en-US"), 1u);
  EXPECT_EQ(snapshot.dictionaries.count("de"), 1u);
  EXPECT_EQ(snapshot.Get(provider).state, DataState::kLoading);
  EXPECT_EQ(second.GetSnapshot().Get(provider).state, DataState::kFailed);
  first.SetSpellcheckDictionaries({{"en-US", ready}, {"de", failed}});
  EXPECT_EQ(first.GetSnapshot().Get(provider).state, DataState::kFailed);
  first.SetSpellcheckDictionaries({{"en-US", ready}});
  snapshot = first.GetSnapshot();
  EXPECT_EQ(snapshot.dictionaries.count("de"), 0u);
  EXPECT_EQ(snapshot.Get(provider).state, DataState::kReady);
  EXPECT_FALSE(snapshot.Get(provider).version);
  first.SetSpellcheckDictionaries({});
  EXPECT_EQ(first.GetSnapshot().Get(provider).state, DataState::kNotConfigured);
  EXPECT_GT(first.GetSnapshot().Get(provider).generation,
            snapshot.Get(provider).generation);
}

TEST(SpellcheckReadinessTest, DoesNotAcceptEvidenceWithoutDataDirectory) {
  DataReadiness readiness;
  readiness.SetDirectoryState(DirectoryState::kInvalid);
  readiness.SetSpellcheckDictionaries(
      {{"en-US", {DataState::kReady, 1, {}}}});
  EXPECT_TRUE(readiness.GetSnapshot().dictionaries.empty());
  EXPECT_EQ(readiness.GetSnapshot().Get(DataProvider::kSpellcheckDictionary).state,
            DataState::kDirectoryInvalid);
}

TEST(DataReadinessTest, BundledEvidenceWaitsForBothEngineSlotsOfItsOwner) {
  DataReadiness first;
  DataReadiness second;
  first.SetDirectoryState(DirectoryState::kAccepted);
  second.SetDirectoryState(first.GetDirectoryState());
  BundledFilterReadiness filters(first);
  BundledFilterReadiness other_filters(second);
  constexpr auto provider = DataProvider::kAdblockFilters;

  filters.RecordEngineResult(true, std::nullopt, true);
  EXPECT_EQ(0u, first.GetSnapshot().Get(provider).generation);
  filters.RecordEngineResult(true, true, true);
  EXPECT_EQ(DataState::kLoading, first.GetSnapshot().Get(provider).state);
  filters.RecordEngineResult(false, std::nullopt, true);
  EXPECT_EQ(DataState::kReady, first.GetSnapshot().Get(provider).state);
  EXPECT_EQ(DataState::kLoading, second.GetSnapshot().Get(provider).state);

  other_filters.RecordEngineResult(false, true, false);
  EXPECT_EQ(DataState::kLoading, second.GetSnapshot().Get(provider).state);
  other_filters.RecordEngineResult(true, std::nullopt, true);
  EXPECT_EQ(DataState::kFailed, second.GetSnapshot().Get(provider).state);
  EXPECT_EQ(DataState::kReady, first.GetSnapshot().Get(provider).state);

  filters.RecordEngineResult(false, false, true);
  filters.RecordEngineResult(true, true, true);
  EXPECT_EQ(DataState::kFailed, first.GetSnapshot().Get(provider).state);
  filters.RecordEngineResult(false, std::nullopt, false);
  EXPECT_EQ(DataState::kFailed, first.GetSnapshot().Get(provider).state);
  filters.RecordEngineResult(false, std::nullopt, true);
  EXPECT_EQ(DataState::kReady, first.GetSnapshot().Get(provider).state);
}

TEST(DataReadinessTest, ClearingLastBundledSourceCompletesLoadAsNotConfigured) {
  DataReadiness readiness;
  readiness.SetDirectoryState(DirectoryState::kAccepted);
  BundledFilterReadiness filters(readiness);
  constexpr auto provider = DataProvider::kAdblockFilters;
  filters.RecordEngineResult(false, std::nullopt, true);
  filters.RecordEngineResult(true, true, true);
  const auto loaded = readiness.GetSnapshot().Get(provider);
  ASSERT_EQ(DataState::kReady, loaded.state);

  filters.RecordEngineResult(true, std::nullopt, true);
  const auto cleared = readiness.GetSnapshot().Get(provider);
  EXPECT_EQ(DataState::kNotConfigured, cleared.state);
  EXPECT_GT(cleared.generation, loaded.generation);
  EXPECT_FALSE(cleared.version);
}

constexpr auto kFilters = DataProvider::kAdblockFilters;
constexpr auto kSpellcheck = DataProvider::kSpellcheckDictionary;

class ReadinessObserver : public DataReadiness::Observer {
 public:
  void OnDataReadinessChanged(DataProvider provider,
                              ProviderReadiness readiness) override {
    changes.emplace_back(provider, std::move(readiness));
  }

  std::vector<std::pair<DataProvider, ProviderReadiness>> changes;
};

TEST(FirstFilterLoadTest, EndsOnceBothEnginesKnowTheirLists) {
  FirstFilterLoad load;
  // Without lists nothing waits, whatever engines report.
  EXPECT_FALSE(load.pending());
  EXPECT_FALSE(load.RecordEngineResult(true, false, true, false));

  load.Expect();
  // Resources alone are no lists, and one engine is not both.
  EXPECT_FALSE(load.RecordEngineResult(true, false, true, true));
  EXPECT_FALSE(load.RecordEngineResult(true, false, true, false));
  EXPECT_TRUE(load.pending());
  EXPECT_FALSE(load.RecordEngineResult(true, false, true, false));
  EXPECT_TRUE(load.pending());
  // Lists that could not be used end the wait, too, and only once.
  EXPECT_TRUE(load.RecordEngineResult(false, false, false, false));
  EXPECT_FALSE(load.pending());
  EXPECT_FALSE(load.RecordEngineResult(false, false, true, false));
}

TEST(FirstFilterLoadTest, ACachedEngineCountsWithItsResources) {
  FirstFilterLoad load;
  load.Expect();
  EXPECT_FALSE(load.RecordEngineResult(false, false, true, false));
  // A cache that is no good is followed by the lists.
  EXPECT_FALSE(load.RecordEngineResult(true, true, false, false));
  EXPECT_FALSE(load.RecordEngineResult(true, false, true, true));
  EXPECT_FALSE(load.RecordEngineResult(true, true, true, false));
  EXPECT_TRUE(load.pending());
  EXPECT_TRUE(load.RecordEngineResult(true, false, true, true));
}

TEST(DataReadinessTest, NoProviderCanStartWithoutAnAcceptedDirectory) {
  DataReadiness readiness;
  for (const auto& provider : readiness.GetSnapshot().providers) {
    EXPECT_EQ(provider.state, DataState::kNotConfigured);
  }
  EXPECT_FALSE(readiness.BeginLoad(kFilters));

  readiness.SetDirectoryState(DirectoryState::kInvalid);
  for (const auto& provider : readiness.GetSnapshot().providers) {
    EXPECT_EQ(provider.state, DataState::kDirectoryInvalid);
    EXPECT_EQ(provider.generation, 0u);
    EXPECT_FALSE(provider.version);
  }
  EXPECT_FALSE(readiness.BeginLoad(kSpellcheck));
}

TEST(DataReadinessTest, VersionsAndGenerationsBelongToTheCurrentProviderLoad) {
  DataReadiness readiness;
  readiness.SetDirectoryState(DirectoryState::kAccepted);
  EXPECT_EQ(readiness.GetSnapshot().Get(kFilters).state, DataState::kLoading);
  const auto stale = readiness.BeginLoad(kFilters);
  const auto current = readiness.BeginLoad(kFilters);
  const auto dictionary = readiness.BeginLoad(kSpellcheck);
  ASSERT_TRUE(stale);
  ASSERT_TRUE(current);
  ASSERT_TRUE(dictionary);
  EXPECT_GT(*current, *stale);
  EXPECT_EQ(*dictionary, *stale);

  readiness.CompleteLoad(kFilters, *stale, true, "wrong");
  EXPECT_EQ(readiness.GetSnapshot().Get(kFilters).state, DataState::kLoading);
  readiness.CompleteLoad(kFilters, *current, true);
  readiness.CompleteLoad(kSpellcheck, *dictionary, true, "10-2");

  auto snapshot = readiness.GetSnapshot();
  EXPECT_EQ(snapshot.Get(kFilters),
            (ProviderReadiness{DataState::kReady, *current, std::nullopt}));
  EXPECT_EQ(snapshot.Get(kSpellcheck),
            (ProviderReadiness{DataState::kReady, *dictionary, "10-2"}));

  const auto next = readiness.BeginLoad(kSpellcheck);
  ASSERT_TRUE(next);
  EXPECT_FALSE(readiness.GetSnapshot().Get(kSpellcheck).version);
  readiness.CompleteLoad(kSpellcheck, *next, false, "unverified");
  readiness.CompleteLoad(kSpellcheck, *next, true, "duplicate");
  snapshot = readiness.GetSnapshot();
  EXPECT_EQ(snapshot.Get(kSpellcheck),
            (ProviderReadiness{DataState::kFailed, *next, std::nullopt}));
}

TEST(DataReadinessTest, ObserversReceiveInOrderAndRemovalDropsPendingEvents) {
  base::test::TaskEnvironment tasks;
  DataReadiness readiness;
  ReadinessObserver observer;
  readiness.SetDirectoryState(DirectoryState::kAccepted);
  readiness.AddObserver(&observer);

  const auto generation = readiness.BeginLoad(kFilters);
  if (generation) {
    readiness.CompleteLoad(kFilters, *generation, true);
  }
  EXPECT_TRUE(observer.changes.empty());
  tasks.RunUntilIdle();
  ASSERT_TRUE(generation);
  ASSERT_EQ(observer.changes.size(), 2u);
  EXPECT_EQ(observer.changes.front(),
            std::make_pair(kFilters, ProviderReadiness{DataState::kLoading,
                                                      *generation, std::nullopt}));
  EXPECT_EQ(observer.changes.back(),
            std::make_pair(kFilters, ProviderReadiness{DataState::kReady,
                                                      *generation, std::nullopt}));

  EXPECT_TRUE(readiness.BeginLoad(kFilters));
  readiness.RemoveObserver(&observer);
  tasks.RunUntilIdle();
  EXPECT_EQ(observer.changes.size(), 2u);
}

}  // namespace
}  // namespace alloy::status
