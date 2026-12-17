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
  base::AutoLock lock(lock_);
  auto& entry = snapshot_.providers[static_cast<std::size_t>(provider)];
  if (entry.state != DataState::kLoading || entry.generation != generation ||
      generation == 0 || directory_ != DirectoryState::kAccepted) {
    return;
  }
  entry.state = ready ? DataState::kReady : DataState::kFailed;
  if (ready) {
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
  if (!sources_accepted && (!result || !engine_loaded)) {
    return;
  }
  result = sources_accepted
               ? std::make_optional(*sources_accepted && engine_loaded)
               : std::nullopt;
  constexpr auto provider = DataProvider::kAdblockFilters;
  const auto generation = readiness_.BeginLoad(provider);
  if (generation && (engine_results_[0] || engine_results_[1])) {
    readiness_.CompleteLoad(provider, *generation,
                            engine_results_[0].value_or(true) &&
                                engine_results_[1].value_or(true));
  }
}

}  // namespace alloy::status
