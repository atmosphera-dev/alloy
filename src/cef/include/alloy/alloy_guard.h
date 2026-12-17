// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef ALLOY_INCLUDE_ALLOY_GUARD_H_
#define ALLOY_INCLUDE_ALLOY_GUARD_H_
#pragma once

#include "include/cef_request_context.h"

#if CEF_API_ADDED(CEF_EXPERIMENTAL)
///
/// EXPERIMENTAL: Copied effective preference and its native policy provenance.
///
/*--cef(source=library,added=experimental)--*/
class AlloyTrafficSettingState : public virtual CefBaseRefCounted {
 public:
  ///
  /// Return the effective preference value.
  ///
  /*--cef()--*/
  virtual bool IsEnabled() = 0;
  ///
  /// Return true if the preference is managed.
  ///
  /*--cef()--*/
  virtual bool IsManaged() = 0;
  ///
  /// Return true if the native preference is user-modifiable.
  ///
  /*--cef()--*/
  virtual bool IsUserModifiable() = 0;
};

///
/// EXPERIMENTAL: Immutable snapshot of all four guest traffic preferences.
///
/*--cef(source=library,added=experimental)--*/
class AlloyTrafficSettings : public virtual CefBaseRefCounted {
 public:
  ///
  /// Read the snapshot for |setting|, or return NULL for an invalid setting.
  ///
  /*--cef()--*/
  virtual CefRefPtr<AlloyTrafficSettingState> Get(
      alloy_traffic_setting_t setting) = 0;
};

///
/// EXPERIMENTAL: One ephemeral Guard denial. Alloy never records this event
/// as history. View/document IDs are zero unless known at the denial boundary.
///
/*--cef(source=library,added=experimental)--*/
class AlloyBlockEvent : public virtual CefBaseRefCounted {
 public:
  ///
  /// Return the traffic class of the denied operation.
  ///
  /*--cef(default_retval=ALLOY_TRAFFIC_CLASS_UNKNOWN)--*/
  virtual alloy_traffic_class_t GetTrafficClass() = 0;
  ///
  /// Return why the Guard denied the operation.
  ///
  /*--cef(default_retval=ALLOY_BLOCK_REASON_OTHER)--*/
  virtual alloy_block_reason_t GetReason() = 0;
  ///
  /// Return the URL or host supplied at admission.
  ///
  /*--cef()--*/
  virtual CefString GetUrlOrHost() = 0;
  ///
  /// Return the native admission entry point.
  ///
  /*--cef()--*/
  virtual CefString GetEntryPoint() = 0;
  ///
  /// Return the number of notifications dropped since the previous delivery.
  ///
  /*--cef()--*/
  virtual uint32_t GetDroppedBefore() = 0;
  ///
  /// Return the original view ID, or zero when unavailable.
  ///
  /*--cef()--*/
  virtual uint64_t GetViewId() = 0;
  ///
  /// Return the original document ID, or zero when unavailable.
  ///
  /*--cef()--*/
  virtual uint64_t GetDocumentId() = 0;
};

///
/// EXPERIMENTAL: Immutable deny-only rule set. A rule cannot enable traffic
/// that the baseline Guard denies.
///
/*--cef(source=library,added=experimental)--*/
class AlloyParentalPolicy : public virtual CefBaseRefCounted {
 public:
  ///
  /// Return the mask of denied classes. Bit N denies class N.
  ///
  /*--cef()--*/
  virtual uint32_t GetDeniedClasses() = 0;
  ///
  /// Copy the denied hosts and registrable domains.
  ///
  /*--cef()--*/
  virtual void GetDeniedHosts(std::vector<CefString>& hosts) = 0;
};

///
/// EXPERIMENTAL: Copy and validate deny-only rules. Bit N of |denied_classes|
/// denies class N; UNKNOWN and undefined bits are invalid. Entries are bare
/// hosts or registrable domains. Invalid input returns NULL. The empty policy
/// allows only traffic that the baseline Guard allows.
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyParentalPolicy> AlloyCreateParentalPolicy(
    uint32_t denied_classes,
    const std::vector<CefString>& denied_hosts);

///
/// EXPERIMENTAL: Live preference changes on the regular browser UI sequence.
///
/*--cef(source=client,added=experimental)--*/
class AlloyTrafficSettingsObserver : public virtual CefBaseRefCounted {
 public:
  ///
  /// Report a change in value or policy provenance.
  ///
  /*--cef()--*/
  virtual void OnTrafficSettingChanged(
      alloy_traffic_setting_t setting,
      CefRefPtr<AlloyTrafficSettingState> state) = 0;
};

///
/// EXPERIMENTAL: Live Guard denials on regular browser UI or the guest
/// session's serialized client sequence. There is no replay.
///
/*--cef(source=client,added=experimental)--*/
class AlloyBlockEventObserver : public virtual CefBaseRefCounted {
 public:
  ///
  /// Receive an event without blocking network admission. Overload drops the
  /// newest notification once 64 are pending or in flight and reports the
  /// accumulated count with the next delivery.
  ///
  /*--cef()--*/
  virtual void OnBlockEvent(CefRefPtr<AlloyBlockEvent> event) = 0;
};

///
/// EXPERIMENTAL: Guest traffic read completion on the client sequence.
///
/*--cef(source=client,added=experimental)--*/
class AlloyTrafficSettingsCallback : public virtual CefBaseRefCounted {
 public:
  ///
  /// Receive a guest-native snapshot, or NULL if unavailable or cancelled.
  ///
  /*--cef(optional_param=settings)--*/
  virtual void OnComplete(CefRefPtr<AlloyTrafficSettings> settings) = 0;
};

///
/// EXPERIMENTAL: Guest traffic or parental update completion on the client
/// sequence, after the guest admits or refuses the update.
///
/*--cef(source=client,added=experimental)--*/
class AlloyGuardUpdateCallback : public virtual CefBaseRefCounted {
 public:
  ///
  /// |applied| is false if refused or cancelled.
  ///
  /*--cef()--*/
  virtual void OnComplete(bool applied) = 0;
};

///
/// EXPERIMENTAL: Read the typed preference of an initialized |context| on
/// browser UI. Returns NULL for invalid or unavailable inputs.
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyTrafficSettingState> AlloyGetTrafficSetting(
    CefRefPtr<CefRequestContext> context,
    alloy_traffic_setting_t setting);

///
/// EXPERIMENTAL: Update an initialized |context| on browser UI. Returns false
/// for managed or nonmodifiable preferences, or invalid inputs.
///
/*--cef(added=experimental)--*/
bool AlloySetTrafficSetting(CefRefPtr<CefRequestContext> context,
                            alloy_traffic_setting_t setting,
                            bool enabled);

///
/// EXPERIMENTAL: Replace the context's preference observer on browser UI.
/// NULL clears it. Read initial values with AlloyGetTrafficSetting.
///
/*--cef(added=experimental,optional_param=observer)--*/
bool AlloyObserveTrafficSettings(
    CefRefPtr<CefRequestContext> context,
    CefRefPtr<AlloyTrafficSettingsObserver> observer);

///
/// EXPERIMENTAL: Replace the context's live Guard observer on browser UI.
/// NULL unbinds the observer, discards pending events and resets the drop count.
///
/*--cef(added=experimental,optional_param=observer)--*/
bool AlloySetBlockEventObserver(CefRefPtr<CefRequestContext> context,
                                CefRefPtr<AlloyBlockEventObserver> observer);

///
/// EXPERIMENTAL: Replace the context's in-memory deny-only policy on browser
/// UI. NULL clears it. An invalid update preserves the previous policy.
///
/*--cef(added=experimental,optional_param=policy)--*/
bool AlloySetParentalPolicy(CefRefPtr<CefRequestContext> context,
                            CefRefPtr<AlloyParentalPolicy> policy);
#endif  // CEF_API_ADDED(CEF_EXPERIMENTAL)
#endif  // ALLOY_INCLUDE_ALLOY_GUARD_H_
