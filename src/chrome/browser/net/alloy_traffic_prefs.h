// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CHROME_BROWSER_NET_ALLOY_TRAFFIC_PREFS_H_
#define CHROME_BROWSER_NET_ALLOY_TRAFFIC_PREFS_H_

#include <array>
#include <optional>
#include <utility>

#include "base/functional/bind.h"
#include "base/functional/callback.h"
#include "components/prefs/pref_change_registrar.h"
#include "components/prefs/pref_registry_simple.h"
#include "components/prefs/pref_service.h"

namespace alloy {
inline constexpr char kFaviconsEnabled[] = "alloy.favicons_enabled";
inline constexpr char kOpenSearchEnabled[] = "alloy.open_search_enabled";
inline constexpr char kDnsPrefetchEnabled[] = "alloy.dns_prefetch_enabled";
inline constexpr char kPreconnectEnabled[] = "alloy.preconnect_enabled";
inline constexpr const char* kTrafficPrefs[] = {
    kFaviconsEnabled, kOpenSearchEnabled, kDnsPrefetchEnabled,
    kPreconnectEnabled};

enum class TrafficSetting { kFavicons, kOpenSearch, kDnsPrefetch, kPreconnect };

struct TrafficSettingState {
  bool enabled;
  bool managed;
  bool user_modifiable;
  bool operator==(const TrafficSettingState&) const = default;
};

inline const char* TrafficSettingPref(TrafficSetting setting) {
  const auto index = static_cast<size_t>(setting);
  return index < std::size(kTrafficPrefs) ? kTrafficPrefs[index] : nullptr;
}

inline std::optional<TrafficSettingState> GetTrafficSetting(
    const PrefService& prefs,
    TrafficSetting setting) {
  const char* key = TrafficSettingPref(setting);
  const auto* pref = key ? prefs.FindPreference(key) : nullptr;
  if (!pref)
    return std::nullopt;
  return TrafficSettingState{prefs.GetBoolean(key), pref->IsManaged(),
                             pref->IsUserModifiable()};
}

inline bool SetTrafficSetting(PrefService& prefs,
                              TrafficSetting setting,
                              bool enabled) {
  const auto state = GetTrafficSetting(prefs, setting);
  if (!state || state->managed || !state->user_modifiable)
    return false;
  prefs.SetBoolean(TrafficSettingPref(setting), enabled);
  return true;
}

// Own on the preference sequence and release before the PrefService.
class TrafficSettingsObserver {
 public:
  using Callback =
      base::RepeatingCallback<void(TrafficSetting, TrafficSettingState)>;

  TrafficSettingsObserver(PrefService& prefs, Callback callback)
      : prefs_(prefs), callback_(std::move(callback)) {
    registrar_.Init(&prefs);
    for (size_t index = 0; index < states_.size(); ++index) {
      const auto setting = static_cast<TrafficSetting>(index);
      states_[index] = GetTrafficSetting(prefs, setting);
      if (states_[index]) {
        registrar_.Add(TrafficSettingPref(setting),
                       base::BindRepeating(&TrafficSettingsObserver::OnChange,
                                           base::Unretained(this), setting));
      }
    }
  }

 private:
  void OnChange(TrafficSetting setting) {
    const auto state = GetTrafficSetting(prefs_, setting);
    auto& previous = states_[static_cast<size_t>(setting)];
    if (!state || state == previous)
      return;
    previous = state;
    // The embedder may release this observation from inside the callback.
    Callback callback = callback_;
    callback.Run(setting, *state);
  }

  PrefService& prefs_;
  Callback callback_;
  std::array<std::optional<TrafficSettingState>, std::size(kTrafficPrefs)>
      states_;
  PrefChangeRegistrar registrar_;
};

inline void RegisterTrafficPrefs(PrefRegistrySimple* registry) {
  registry->RegisterBooleanPref(kFaviconsEnabled, true);
  registry->RegisterBooleanPref(kOpenSearchEnabled, false);
  registry->RegisterBooleanPref(kDnsPrefetchEnabled, false);
  registry->RegisterBooleanPref(kPreconnectEnabled, false);
}
}  // namespace alloy
#endif
