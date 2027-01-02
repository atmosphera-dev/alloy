// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_SITE_RECORDS_NATIVE_PROFILE_CONFIGURATION_H_
#define BRAVE_ALLOY_SITE_RECORDS_NATIVE_PROFILE_CONFIGURATION_H_

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "base/functional/callback_helpers.h"
#include "base/memory/weak_ptr.h"
#include "base/supports_user_data.h"
#include "brave/alloy/site_records/record_capability.h"
#include "components/keyed_service/core/service_creation_gate.h"
#include "components/prefs/persistent_pref_store.h"
#include "url/origin.h"

namespace alloy::site_records {

// Inputs chosen by the engine before native Profile construction. The native
// Profile owns this object until after its services and PrefService are gone.
// The injected release callback keeps its explicit encrypted owner alive without
// making the native component import or know its CEF/embedder consumer.
class NativeProfileConfiguration final {
 public:
  // The profile consumer owns its projection and construction/teardown barrier.
  // This common input knows neither a site-settings store nor an AdBlock owner.
  struct Bindings {
    scoped_refptr<PersistentPrefStore> prefs;
    // Answers for the UI-owned life of the context, never for the files.
    base::RepeatingCallback<bool()> admitted;
    base::RepeatingCallback<bool(const url::Origin&)> record_working_state_admitted;
    base::OnceCallback<bool(base::OnceClosure)> begin_construction;
    base::RepeatingClosure construction_finished;
    base::OnceClosure finish_teardown;
    base::OnceCallback<void(base::SupportsUserData&)> attach_consumer;
    base::RepeatingCallback<void(const GURL&, const url::Origin&)> committed_visit;
  };
  NativeProfileConfiguration(RecordCapability profile_settings,
                             Bindings bindings,
                             base::OnceClosure release_owner);
  ~NativeProfileConfiguration();
  NativeProfileConfiguration(const NativeProfileConfiguration&) = delete;
  NativeProfileConfiguration& operator=(const NativeProfileConfiguration&) = delete;

  // Whether this context is still in use, as its UI owner decides. It changes only on
  // UI, so it holds for a whole task. Files can close below a live context because of
  // damage: whoever opens one asks its capability, and takes the refusal.
  bool admitted() const;
  // No from the moment that a lock or damage closes the files, on any sequence. Reads
  // only the capability, so it never waits, and deleting a site does not change it.
  bool files_open() const;
  // Whether a document may still arrive. The UI owner says no from the moment that a lock
  // begins, while the services go on until the pages have ended.
  bool navigation_open() const { return !navigation_open_ || navigation_open_.Run(); }
  void SetNavigationAdmission(base::RepeatingCallback<bool()> open);
  // Sites whose record is damaged. Without what it holds, a site would look like one
  // that was never visited, so until the record is deleted no request to them leaves
  // and no document of them stays. The UI owner has the list, and ends the documents of
  // a site when it hears of one that was on its way.
  using RefusedSites = base::RepeatingCallback<std::vector<std::string>()>;
  void SetRefusedSites(RefusedSites sites,
                       base::RepeatingCallback<void(const std::string&)> document_arrived);
  std::vector<std::string> refused_sites() const;
  bool RefusesSite(const url::Origin& origin) const;
  void RefusedDocumentArrived(const url::Origin& origin) const;
  base::RepeatingCallback<bool(const url::Origin&)> record_working_state_admission() const {
    return bindings_.record_working_state_admitted;
  }
  bool BeginConstruction();
  void SetTeardownHandler(base::OnceClosure teardown);
  void ConstructionFinished();
  ServiceCreationGate::Callback service_creation_gate() const;
  const RecordCapability& original_generation() const { return profile_settings_; }
  scoped_refptr<PersistentPrefStore> prefs() const { return bindings_.prefs; }
  StorageMode mode() const { return profile_settings_.mode(); }
  bool SharesOwnerWith(const NativeProfileConfiguration& other) const;
  void DidCommitSiteVisit(const GURL& url, const url::Origin& origin) const;
  // Typed consumer adapters retain their own private inputs here. Only the
  // adapter knows its key/type; common lifecycle code never interprets them.
  void SetConsumerData(const void* key,
                       std::unique_ptr<base::SupportsUserData::Data> data);
  const base::SupportsUserData::Data* GetConsumerData(const void* key) const;
  // Before path intake, key selection, prefs and keyed services. Get is a weak
  // association only; the native Profile retains the sole configuration owner.
  void Attach(base::SupportsUserData& context);
  static NativeProfileConfiguration* Get(const base::SupportsUserData& context);
  base::WeakPtr<NativeProfileConfiguration> GetWeakPtr() { return weak_factory_.GetWeakPtr(); }

 private:
  class ConsumerData final : public base::SupportsUserData {
   public:
    ~ConsumerData() override = default;
  };
  void RequestTeardown();
  base::ScopedClosureRunner release_owner_;
  ConsumerData consumer_data_;
  const RecordCapability profile_settings_;
  Bindings bindings_;
  base::RepeatingCallback<bool()> navigation_open_;
  RefusedSites refused_sites_;
  base::RepeatingCallback<void(const std::string&)> refused_document_arrived_;
  bool construction_started_ = false;
  bool teardown_requested_ = false;
  base::OnceClosure teardown_;
  mutable base::WeakPtrFactory<NativeProfileConfiguration> weak_factory_{this};
};

// A native service may own a named portion of the already-selected input. This
// view changes key names only; storage/lifetime/admission stay with that input.
scoped_refptr<PersistentPrefStore> NativeProfilePrefsForNamespace(
    const NativeProfileConfiguration& configuration, std::string_view prefix);

}  // namespace alloy::site_records
#endif
