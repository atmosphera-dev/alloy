// Copyright (c) 2022 The Brave Authors. All rights reserved.
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this file,
// You can obtain one at https://mozilla.org/MPL/2.0/.
#include "brave/components/brave_shields/core/browser/ad_block_filters_provider_manager.h"
#include <algorithm>
#include <limits>
#include "base/check.h"
#include "base/check_op.h"
#include "base/functional/bind.h"
#include "base/location.h"
#include "base/notreached.h"
#include "base/task/sequenced_task_runner.h"
namespace brave_shields {
AdBlockFiltersProviderManager::AdBlockFiltersProviderManager()=default;
AdBlockFiltersProviderManager::~AdBlockFiltersProviderManager()=default;
void AdBlockFiltersProviderManager::InvalidateLoads(bool which) {
  for(auto it=pending_.begin();it!=pending_.end();) {
    if(it->second.is_default==which)it=pending_.erase(it);else ++it;
  }
  NotifyInvalidated(which);
}
void AdBlockFiltersProviderManager::AddProvider(AdBlockFiltersProvider* provider,bool which) {
  auto rv=which ? default_engine_filters_providers_.insert(provider) : additional_engine_filters_providers_.insert(provider);
  DCHECK(rv.second);added_[{which,provider}]=++next_added_;
  provider->AddObserver(this);InvalidateLoads(which);
}
void AdBlockFiltersProviderManager::RemoveProvider(AdBlockFiltersProvider* provider,bool which) {
  auto& providers=which ? default_engine_filters_providers_ : additional_engine_filters_providers_;
  auto found=providers.find(provider);DCHECK(found!=providers.end());providers.erase(found);
  added_.erase({which,provider});
  InvalidateLoads(which);NotifyObservers(which);
}
void AdBlockFiltersProviderManager::MaybeNotifyObserver(AdBlockFiltersProvider::Observer& observer,bool which) {
  if(AreAllProvidersInitialized(which))observer.OnChanged(which);
}
void AdBlockFiltersProviderManager::ForceNotifyObserver(AdBlockFiltersProvider::Observer& observer,bool which) {
  MaybeNotifyObserver(observer,which);
}
std::string AdBlockFiltersProviderManager::GetNameForDebugging(){return "AdBlockFiltersProviderManager";}
const base::flat_set<raw_ptr<AdBlockFiltersProvider>>& AdBlockFiltersProviderManager::GetProviders(bool which) const {
  return which ? default_engine_filters_providers_ : additional_engine_filters_providers_;
}
void AdBlockFiltersProviderManager::OnChanged(bool which) {
  InvalidateLoads(which);
  // Every load before is revoked now. So this must never be swallowed, or
  // nothing loads again.
  if(AreAllProvidersInitialized(which))NotifyObservers(which);
}
bool AdBlockFiltersProviderManager::AreAllProvidersInitialized(bool which) const {
  const auto& providers=GetProviders(which);if(providers.empty())return false;
  for(AdBlockFiltersProvider* provider:providers)if(!provider->IsInitialized())return false;
  return true;
}
std::vector<raw_ptr<AdBlockFiltersProvider>> AdBlockFiltersProviderManager::ProvidersInOrder(bool which) const {
  const auto& providers=GetProviders(which);
  std::vector<raw_ptr<AdBlockFiltersProvider>> ordered(providers.begin(),providers.end());
  std::ranges::sort(ordered,{},[&](const raw_ptr<AdBlockFiltersProvider>& provider) {
    return std::pair(provider->GetNameForDebugging(),added_.at({which,provider}));
  });
  return ordered;
}
void AdBlockFiltersProviderManager::LoadFilterSet(Loaded){NOTREACHED();}
void AdBlockFiltersProviderManager::LoadFilterSetForEngine(bool which,Loaded done) {
  CHECK_NE(next_load_,std::numeric_limits<uint64_t>::max());const auto id=++next_load_;
  const auto providers=ProvidersInOrder(which);
  pending_.emplace(id,Pending{which,std::move(done),std::vector<Parse>(providers.size()),providers.size()});
  if(providers.empty()){FinishLoad(id);return;}
  for(size_t place=0;place<providers.size();++place)task_tracker_.PostTask(
      base::SequencedTaskRunner::GetCurrentDefault().get(),FROM_HERE,
      base::BindOnce(&AdBlockFiltersProvider::LoadFilterSet,providers[place]->AsWeakPtr(),
          base::BindOnce(&AdBlockFiltersProviderManager::SourceLoaded,weak_factory_.GetWeakPtr(),id,place)));
}
void AdBlockFiltersProviderManager::SourceLoaded(uint64_t id,size_t place,Parse parse) {
  auto found=pending_.find(id);if(found==pending_.end())return;
  auto& load=found->second;load.results[place]=std::move(parse);
  CHECK_GT(load.remaining,0u);if(--load.remaining==0)FinishLoad(id);
}
void AdBlockFiltersProviderManager::FinishLoad(uint64_t id) {
  auto found=pending_.find(id);CHECK(found!=pending_.end());
  auto done=std::move(found->second.done);auto results=std::move(found->second.results);pending_.erase(found);
  // The order of the providers, whichever answered first: a compiled engine fits
  // only the same lists in the same order. Private callbacks are owned here until
  // the entire snapshot is ready. External loaders hold only id+weak.
  std::move(done).Run(base::BindOnce([](std::vector<Parse> results,rust::Box<adblock::FilterSet>* set) {
    for(auto& parse:results)std::move(parse).Run(set);
  },std::move(results)));
}
}  // namespace brave_shields
