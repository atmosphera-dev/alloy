// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef ALLOY_INCLUDE_ALLOY_GUEST_DEVTOOLS_H_
#define ALLOY_INCLUDE_ALLOY_GUEST_DEVTOOLS_H_
#pragma once
#include "include/cef_base.h"
#if CEF_API_ADDED(CEF_EXPERIMENTAL)
///
/// EXPERIMENTAL: One guest view's DevTools messages on a dedicated serialized
/// client sequence. Callbacks may reenter the endpoint. Alloy keeps no copy of
/// a delivered message.
///
/*--cef(source=client,added=experimental)--*/
class AlloyGuestDevToolsHandler : public virtual CefBaseRefCounted {
 public:
  ///
  /// One UTF-8 JSON message: a command's reply, an event, or the error reply
  /// for a command that guest sessions refuse. |message| is valid only during
  /// this callback. Messages arrive in order and wait while a callback runs.
  ///
  /*--cef()--*/
  virtual void OnMessage(const void* message, size_t message_size) = 0;
  ///
  /// The channel failed or this session doesn't offer DevTools. OnClosed
  /// follows.
  ///
  /*--cef()--*/
  virtual void OnUnavailable() = 0;
  ///
  /// Final callback, exactly once: after Stop, after OnUnavailable, or when the
  /// view or session closed. AlloyGuestView::GetDevTools then returns a new
  /// endpoint. The session's OnClosed follows this callback.
  ///
  /*--cef()--*/
  virtual void OnClosed() = 0;
};
///
/// EXPERIMENTAL: Private Chrome DevTools Protocol channel to one guest view's
/// page. There is no port, socket or frontend. Commands outside the allowlist
/// in docs/guest-devtools.md are refused inside the guest with an error reply.
/// The channel stays attached across navigations and renderer loss. Methods
/// are thread-safe and asynchronous.
///
/*--cef(source=library,added=experimental)--*/
class AlloyGuestDevTools : public virtual CefBaseRefCounted {
 public:
  ///
  /// Attach |handler| and open the channel. One start per endpoint. False means
  /// nothing was started and no callback follows. After true, the handler gets
  /// exactly one OnClosed.
  ///
  /*--cef()--*/
  virtual bool Start(CefRefPtr<AlloyGuestDevToolsHandler> handler) = 0;
  ///
  /// Queue one command: a UTF-8 JSON object with an integer "id", a "method"
  /// and optional "params". |message| is copied. True means queued; the reply
  /// or refusal arrives in OnMessage. False for empty, non-UTF-8 or larger than
  /// 64 MiB input, and before Start or after the channel ended.
  ///
  /*--cef()--*/
  virtual bool SendMessage(const void* message, size_t message_size) = 0;
  ///
  /// Detach. Undelivered messages are dropped, the guest frees everything its
  /// domains had buffered, and OnClosed follows. A callback already running can
  /// finish. Idempotent.
  ///
  /*--cef()--*/
  virtual void Stop() = 0;
};
#endif
#endif  // ALLOY_INCLUDE_ALLOY_GUEST_DEVTOOLS_H_
