// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_STATUS_DATA_READINESS_H_
#define BRAVE_ALLOY_STATUS_DATA_READINESS_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>

#include "base/functional/callback_helpers.h"
#include "base/memory/scoped_refptr.h"
#include "base/observer_list_threadsafe.h"
#include "base/synchronization/lock.h"
#include "base/thread_annotations.h"

namespace alloy::status {

enum class DataProvider {
  kAdblockDefaultResources,
  kAdblockFilterCatalog,
  kAdblockFilters,
  kLocalDataFiles,
  kSpellcheckDictionary,
  kCount,
};

enum class DirectoryState { kNotConfigured, kInvalid, kAccepted };
enum class DataState {
  kNotConfigured,
  kDirectoryInvalid,
  kLoading,
  kReady,
  kFailed,
};

struct ProviderReadiness {
  DataState state = DataState::kNotConfigured;
  // Nonzero after the first real load attempt. Scoped to this provider.
  uint64_t generation = 0;
  std::optional<std::string> version;

  bool operator==(const ProviderReadiness&) const = default;
};

struct DataReadinessSnapshot {
  using Dictionaries = std::map<std::string, ProviderReadiness>;

  ProviderReadiness Get(DataProvider provider) const;

  std::array<ProviderReadiness, static_cast<std::size_t>(DataProvider::kCount)>
      providers;
  Dictionaries dictionaries;
};

class DataReadiness {
 public:
  class Observer {
   public:
    virtual void OnDataReadinessChanged(DataProvider provider,
                                        ProviderReadiness readiness) = 0;

   protected:
    virtual ~Observer() = default;
  };

  DataReadiness();
  ~DataReadiness();

  // Set once by startup from the embedder's final command line.
  void SetDirectoryState(DirectoryState state);
  DirectoryState GetDirectoryState() const;
  DataReadinessSnapshot GetSnapshot() const;

  // A new attempt supersedes an older pending result for the same provider.
  // An absent token means no valid directory was configured.
  std::optional<uint64_t> BeginLoad(DataProvider provider);
  void CompleteLoad(DataProvider provider,
                    uint64_t generation,
                    bool ready,
                    std::optional<std::string> version = std::nullopt);

  // Called by the owning spellcheck service with its current language set.
  void SetSpellcheckDictionaries(
      DataReadinessSnapshot::Dictionaries dictionaries);

  // Register/unregister on the observer's sequence. Notifications are queued,
  // and pending notifications are dropped after removal.
  void AddObserver(Observer* observer);
  void RemoveObserver(Observer* observer);
  // The returned removal keeps the notification list, not the provider, alive.
  // Destroy it on the registration sequence before destroying |observer|.
  base::ScopedClosureRunner Subscribe(Observer* observer);

 private:
  friend class BundledFilterReadiness;

  void CompleteLoad(DataProvider provider,
                    uint64_t generation,
                    DataState terminal_state,
                    std::optional<std::string> version = std::nullopt);

  using ObserverList = base::ObserverListThreadSafe<
      Observer, base::RemoveObserverPolicy::kAddingSequenceOnly>;

  void Notify(DataProvider provider, const ProviderReadiness& readiness)
      EXCLUSIVE_LOCKS_REQUIRED(lock_);

  mutable base::Lock lock_;
  std::optional<DirectoryState> directory_ GUARDED_BY(lock_);
  DataReadinessSnapshot snapshot_ GUARDED_BY(lock_);
  const scoped_refptr<ObserverList> observers_;
};

DataReadiness& ProcessDataReadiness();
bool HasBundledAdblockData(const DataReadinessSnapshot& snapshot);

// Each native AdBlockService owns a pair of engines. Only a replacement
// confirmed by its current native load epoch can publish through this owner.
class BundledFilterReadiness {
 public:
  explicit BundledFilterReadiness(DataReadiness& readiness);

  // nullopt is a full filter set with no bundled inputs. Resource-only loads
  // and unbound DAT reads do not call this method.
  void RecordEngineResult(bool is_default_engine,
                          std::optional<bool> sources_accepted,
                          bool engine_loaded);

 private:
  enum class EngineResult { kUnreported, kAbsent, kReady, kFailed };

  DataReadiness& readiness_;
  std::array<EngineResult, 2> engine_results_{};
};

// Whether the engines of one native AdBlockService still wait for their lists.
class FirstFilterLoad {
 public:
  // Both engines will report what became of their lists.
  void Expect();
  bool pending() const { return pending_[0] || pending_[1]; }
  // A list that could not be read ends the wait like one that was. A cached
  // engine counts once its resources are there, too. True if the wait is over
  // with this result.
  bool RecordEngineResult(bool is_default_engine,
                          bool cached,
                          bool loaded,
                          bool resources_only);

 private:
  std::array<bool, 2> pending_{};
  std::array<bool, 2> has_filters_{};
};

class CustomFilterReadiness {
 public:
  // A value describes a committed replacement of the additional engine.
  // Returns whether the source epoch may still publish source readiness.
  bool RecordEnginePublication(std::optional<bool> custom_rules,
                               bool source_epoch_current);
  bool active() const { return active_; }

 private:
  bool active_ = false;
};

}  // namespace alloy::status

#endif  // BRAVE_ALLOY_STATUS_DATA_READINESS_H_
