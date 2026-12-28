// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/status/data_readiness.h"

#include <utility>

#include "base/check.h"
#include "base/functional/bind.h"
#include "base/location.h"
#include "base/no_destructor.h"

namespace alloy::status {
namespace {

DataState InitialState(DirectoryState state) {
  switch (state) {
    case DirectoryState::kNotConfigured:
      return DataState::kNotConfigured;
    case DirectoryState::kInvalid:
      return DataState::kDirectoryInvalid;
    case DirectoryState::kAccepted:
      return DataState::kLoading;
  }
}

DataState SpellcheckState(
    const DataReadinessSnapshot::Dictionaries& dictionaries) {
  auto state = DataState::kNotConfigured;
  for (const auto& [language, readiness] : dictionaries) {
    if (readiness.state == DataState::kLoading) {
      return DataState::kLoading;
    }
    if (readiness.state == DataState::kFailed) {
      state = DataState::kFailed;
    } else if (state == DataState::kNotConfigured &&
               readiness.state == DataState::kReady) {
      state = DataState::kReady;
    }
  }
  return state;
}

}  // namespace

ProviderReadiness DataReadinessSnapshot::Get(DataProvider provider) const {
  return providers[static_cast<std::size_t>(provider)];
}

DataReadiness::DataReadiness()
    : observers_(base::MakeRefCounted<ObserverList>(
          base::ObserverListPolicy::EXISTING_ONLY)) {}

DataReadiness::~DataReadiness() = default;

void DataReadiness::SetDirectoryState(DirectoryState state) {
  base::AutoLock lock(lock_);
  CHECK(!directory_);
  directory_ = state;
  for (std::size_t index = 0; index < snapshot_.providers.size(); ++index) {
    auto& entry = snapshot_.providers[index];
    const auto initial = InitialState(state);
    if (entry.state != initial) {
      entry.state = initial;
      Notify(static_cast<DataProvider>(index), entry);
    }
  }
}

DataReadinessSnapshot DataReadiness::GetSnapshot() const {
  base::AutoLock lock(lock_);
  return snapshot_;
}

DirectoryState DataReadiness::GetDirectoryState() const {
  base::AutoLock lock(lock_);
  return directory_.value_or(DirectoryState::kNotConfigured);
}

std::optional<uint64_t> DataReadiness::BeginLoad(DataProvider provider) {
  base::AutoLock lock(lock_);
  if (directory_ != DirectoryState::kAccepted) {
    return std::nullopt;
  }
  auto& entry = snapshot_.providers[static_cast<std::size_t>(provider)];
  ++entry.generation;
  entry.state = DataState::kLoading;
  entry.version.reset();
  Notify(provider, entry);
  return entry.generation;
}

void DataReadiness::CompleteLoad(DataProvider provider,
                                uint64_t generation,
                                bool ready,
                                std::optional<std::string> version) {
  CompleteLoad(provider, generation,
               ready ? DataState::kReady : DataState::kFailed,
               std::move(version));
}

void DataReadiness::CompleteLoad(DataProvider provider,
                                uint64_t generation,
                                DataState terminal_state,
                                std::optional<std::string> version) {
  base::AutoLock lock(lock_);
  auto& entry = snapshot_.providers[static_cast<std::size_t>(provider)];
  if (entry.state != DataState::kLoading || entry.generation != generation ||
      generation == 0 || directory_ != DirectoryState::kAccepted) {
    return;
  }
  entry.state = terminal_state;
  if (terminal_state == DataState::kReady) {
    entry.version = std::move(version);
  }
  Notify(provider, entry);
}

void DataReadiness::SetSpellcheckDictionaries(
    DataReadinessSnapshot::Dictionaries dictionaries) {
  base::AutoLock lock(lock_);
  if (directory_ != DirectoryState::kAccepted) {
    return;
  }
  constexpr auto provider = DataProvider::kSpellcheckDictionary;
  auto& aggregate = snapshot_.providers[static_cast<std::size_t>(provider)];
  const auto state = SpellcheckState(dictionaries);
  if (aggregate.state == state && snapshot_.dictionaries == dictionaries) {
    return;
  }
  const auto generation = aggregate.generation +
                          (dictionaries.empty() && !aggregate.generation ? 0 : 1);
  snapshot_.dictionaries = std::move(dictionaries);
  aggregate = {state, generation, std::nullopt};
  Notify(provider, aggregate);
}

void DataReadiness::AddObserver(Observer* observer) {
  observers_->AddObserver(observer);
}

void DataReadiness::RemoveObserver(Observer* observer) {
  observers_->RemoveObserver(observer);
}

base::ScopedClosureRunner DataReadiness::Subscribe(Observer* observer) {
  AddObserver(observer);
  return base::ScopedClosureRunner(base::BindOnce(
      base::IgnoreResult(&ObserverList::RemoveObserver), observers_,
      base::Unretained(observer)));
}

void DataReadiness::Notify(DataProvider provider,
                           const ProviderReadiness& readiness) {
  // Posting under the state lock preserves publication order. Observer code
  // always runs later on the registering sequence.
  observers_->Notify(FROM_HERE, &Observer::OnDataReadinessChanged, provider,
                     readiness);
}

DataReadiness& ProcessDataReadiness() {
  static base::NoDestructor<DataReadiness> readiness;
  return *readiness;
}

bool HasBundledAdblockData(const DataReadinessSnapshot& snapshot) {
  return snapshot.Get(DataProvider::kAdblockDefaultResources).state ==
             DataState::kReady &&
         snapshot.Get(DataProvider::kAdblockFilters).state == DataState::kReady;
}

BundledFilterReadiness::BundledFilterReadiness(DataReadiness& readiness)
    : readiness_(readiness) {}

void BundledFilterReadiness::RecordEngineResult(
    bool is_default_engine,
    std::optional<bool> sources_accepted,
    bool engine_loaded) {
  auto& result = engine_results_[is_default_engine ? 0 : 1];
  if (!sources_accepted) {
    // Failed replacements leave the previous engine and its inputs in place.
    if (!engine_loaded || result == EngineResult::kAbsent) {
      return;
    }
    result = EngineResult::kAbsent;
  } else {
    result = *sources_accepted && engine_loaded ? EngineResult::kReady
                                                : EngineResult::kFailed;
  }

  const auto [primary, additional] = engine_results_;
  if (primary == EngineResult::kUnreported ||
      additional == EngineResult::kUnreported) {
    return;
  }
  auto terminal_state = DataState::kNotConfigured;
  if (primary == EngineResult::kFailed || additional == EngineResult::kFailed) {
    terminal_state = DataState::kFailed;
  } else if (primary == EngineResult::kReady ||
             additional == EngineResult::kReady) {
    terminal_state = DataState::kReady;
  }
  constexpr auto provider = DataProvider::kAdblockFilters;
  if (const auto generation = readiness_.BeginLoad(provider)) {
    readiness_.CompleteLoad(provider, *generation, terminal_state);
  }
}

void FirstFilterLoad::Expect() {
  pending_ = {true, true};
}

bool FirstFilterLoad::RecordEngineResult(bool is_default_engine,
                                         bool cached,
                                         bool loaded,
                                         bool resources_only) {
  const std::size_t engine = is_default_engine ? 0 : 1;
  if (!pending_[engine]) {
    return false;
  }
  // A cached engine that could not be used is followed by the lists.
  has_filters_[engine] |= cached ? loaded : !resources_only;
  if (cached || !has_filters_[engine]) {
    return false;
  }
  pending_[engine] = false;
  return !pending();
}

bool CustomFilterReadiness::RecordEnginePublication(
    std::optional<bool> custom_rules,
    bool source_epoch_current) {
  // The original epoch may be revoked after the engine swap and before its
  // reply. The rules still describe the installed engine until it is replaced.
  if (custom_rules) {
    active_ = *custom_rules;
  }
  return source_epoch_current;
}

}  // namespace alloy::status
