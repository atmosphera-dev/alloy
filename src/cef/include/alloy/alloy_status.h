// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef ALLOY_INCLUDE_ALLOY_STATUS_H_
#define ALLOY_INCLUDE_ALLOY_STATUS_H_
#pragma once

#include "include/cef_browser.h"
#include "include/cef_request_context.h"

#if CEF_API_ADDED(CEF_EXPERIMENTAL)
///
/// EXPERIMENTAL: Immutable result from one native bundled-data provider.
///
/*--cef(source=library,added=experimental)--*/
class AlloyDataProviderStatus : public virtual CefBaseRefCounted {
 public:
  ///
  /// Return the native provider's readiness state.
  ///
  /*--cef(default_retval=ALLOY_DATA_NOT_CONFIGURED)--*/
  virtual alloy_data_readiness_state_t GetState() = 0;
  ///
  /// Return the provider-local generation, or zero before the first attempt.
  ///
  /*--cef()--*/
  virtual uint64_t GetGeneration() = 0;
  ///
  /// Return the provider's reported version, or empty if it did not report one.
  ///
  /*--cef()--*/
  virtual CefString GetVersion() = 0;
};

///
/// EXPERIMENTAL: Immutable copy of bundled-data readiness in the owning process
/// and context. Keep it independently of the request context or guest session.
///
/*--cef(source=library,added=experimental)--*/
class AlloyDataReadiness : public virtual CefBaseRefCounted {
 public:
  ///
  /// Return the status for |provider|, or NULL for an invalid provider.
  ///
  /*--cef()--*/
  virtual CefRefPtr<AlloyDataProviderStatus> Get(
      alloy_data_provider_t provider) = 0;
  ///
  /// Copy the language tags of the spellcheck dictionaries in this snapshot.
  ///
  /*--cef()--*/
  virtual void GetDictionaryLanguages(std::vector<CefString>& languages) = 0;
  ///
  /// Return the status for a dictionary language, or NULL if absent.
  ///
  /*--cef()--*/
  virtual CefRefPtr<AlloyDataProviderStatus> GetDictionary(
      const CefString& language) = 0;
};

///
/// EXPERIMENTAL: Live readiness snapshots delivered on regular browser UI or
/// the guest session's serialized client sequence.
///
/*--cef(source=client,added=experimental)--*/
class AlloyDataReadinessObserver : public virtual CefBaseRefCounted {
 public:
  ///
  /// Receive the latest snapshot after a provider change. Several native
  /// changes can be reflected in one snapshot.
  ///
  /*--cef()--*/
  virtual void OnDataReadinessChanged(
      CefRefPtr<AlloyDataReadiness> readiness) = 0;
};

///
/// EXPERIMENTAL: Result of an asynchronous guest readiness query.
///
/*--cef(source=client,added=experimental)--*/
class AlloyDataReadinessCallback : public virtual CefBaseRefCounted {
 public:
  ///
  /// Receive guest-native readiness or NULL if unavailable or cancelled.
  ///
  /*--cef(optional_param=readiness)--*/
  virtual void OnComplete(CefRefPtr<AlloyDataReadiness> readiness) = 0;
};

///
/// EXPERIMENTAL: Immutable engine-wide capability result.
///
/*--cef(source=library,added=experimental)--*/
class AlloyCapabilityStatus : public virtual CefBaseRefCounted {
 public:
  ///
  /// Return the capability state.
  ///
  /*--cef(default_retval=ALLOY_CAPABILITY_UNAVAILABLE_ENVIRONMENT)--*/
  virtual alloy_capability_state_t GetState() = 0;
  ///
  /// Return a diagnostic reason. Empty for an available capability.
  ///
  /*--cef()--*/
  virtual CefString GetReason() = 0;
};

///
/// EXPERIMENTAL: Read-only native protection snapshot for one HTTP(S) origin.
///
/*--cef(source=library,added=experimental)--*/
class AlloyEffectiveProtection : public virtual CefBaseRefCounted {
 public:
  ///
  /// Return whether Shields is enabled.
  ///
  /*--cef()--*/
  virtual bool IsShieldsEnabled() = 0;
  ///
  /// Return the effective ad block mode.
  ///
  /*--cef(default_retval=ALLOY_ADBLOCK_ALLOW)--*/
  virtual alloy_adblock_mode_t GetAdblockMode() = 0;
  ///
  /// Return the effective fingerprint protection mode.
  ///
  /*--cef(default_retval=ALLOY_FINGERPRINT_ALLOW)--*/
  virtual alloy_fingerprint_mode_t GetFingerprintMode() = 0;
  ///
  /// Return whether script blocking is enabled.
  ///
  /*--cef()--*/
  virtual bool IsNoscriptEnabled() = 0;
  ///
  /// Return the effective policy for unpartitioned cookies.
  ///
  /*--cef(default_retval=ALLOY_COOKIE_BLOCK)--*/
  virtual alloy_cookie_blocking_t GetCookieBlocking() = 0;
  ///
  /// Return whether bundled resources and the context's filters are ready.
  ///
  /*--cef()--*/
  virtual bool IsAdblockDataReady() = 0;
  ///
  /// Return whether native Shields is applying an accepted custom filter set.
  ///
  /*--cef()--*/
  virtual bool HasActiveCustomFilters() = 0;
  ///
  /// Return the currently attached embedded-state scope.
  ///
  /*--cef(default_retval=ALLOY_EMBEDDED_SCOPE_NONE)--*/
  virtual alloy_status_embedded_scope_t GetEmbeddedStateScope() = 0;
};

///
/// EXPERIMENTAL: Result of an asynchronous guest view protection query.
///
/*--cef(source=client,added=experimental)--*/
class AlloyEffectiveProtectionCallback : public virtual CefBaseRefCounted {
 public:
  ///
  /// Receive the guest-native snapshot or NULL if unavailable or cancelled.
  ///
  /*--cef(optional_param=protection)--*/
  virtual void OnComplete(CefRefPtr<AlloyEffectiveProtection> protection) = 0;
};

///
/// EXPERIMENTAL: Read bundled-data readiness for an initialized |context| on
/// browser UI. Return NULL if the context is invalid or unavailable.
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyDataReadiness> AlloyGetDataReadiness(
    CefRefPtr<CefRequestContext> context);

///
/// EXPERIMENTAL: Replace the context's readiness observer on browser UI.
/// NULL clears it, including pending notifications. Read initial values with
/// AlloyGetDataReadiness. Return false if the context is unavailable.
///
/*--cef(added=experimental,optional_param=observer)--*/
bool AlloyObserveDataReadiness(
    CefRefPtr<CefRequestContext> context,
    CefRefPtr<AlloyDataReadinessObserver> observer);

///
/// EXPERIMENTAL: Query engine-wide support. When the local CEF browser engine
/// is initialized, call on browser UI so the default context can supply its
/// dictionary readiness. Before initialization the process evidence alone
/// applies. Return NULL for invalid inputs or sequence.
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyCapabilityStatus> AlloyQueryCapability(
    alloy_capability_t capability);

///
/// EXPERIMENTAL: Read effective protection for |origin| on browser UI. Without
/// a browser or frame this reads origin settings. With a browser only it reads
/// the main document; with a frame it reads that document. Any supplied browser
/// and frame must agree. Return NULL for an unavailable context, unsupported
/// origin, or a document that is no longer active or does not match the origin
/// and context.
///
/*--cef(added=experimental,optional_param=browser,optional_param=frame)--*/
CefRefPtr<AlloyEffectiveProtection> AlloyGetEffectiveProtection(
    CefRefPtr<CefRequestContext> context,
    const CefString& origin,
    CefRefPtr<CefBrowser> browser,
    CefRefPtr<CefFrame> frame);
#endif  // CEF_API_ADDED(CEF_EXPERIMENTAL)
#endif  // ALLOY_INCLUDE_ALLOY_STATUS_H_
