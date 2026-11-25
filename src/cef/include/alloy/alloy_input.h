// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CEF_INCLUDE_ALLOY_ALLOY_INPUT_H_
#define CEF_INCLUDE_ALLOY_ALLOY_INPUT_H_
#pragma once

#include "include/alloy/alloy_guest_stream.h"
#include "include/cef_browser.h"

#if CEF_API_ADDED(CEF_EXPERIMENTAL)

///
/// Immutable raw seat event. Use the typed factories below. Coordinates use
/// the presented surface's DIP, including out-of-bounds captured coordinates.
///
/*--cef(source=library,added=experimental)--*/
class AlloyRawInput : public virtual CefBaseRefCounted {};

///
/// A single presented input epoch. Keep the same target across paints in that
/// epoch. A regular OSR owner must retire it on UI before navigation, resize,
/// popup changes or close. A guest owner retires on admitted geometry/document
/// change or close. A retained reference cannot make a retired target usable.
///
/*--cef(source=library,added=experimental)--*/
class AlloyInputTarget : public virtual CefBaseRefCounted {
 public:
  ///
  /// Invalidate outstanding work at the presentation boundary. For regular
  /// OSR, call on CEF UI; for guest targets any sequence is allowed.
  ///
  /*--cef()--*/
  virtual void Retire() = 0;
};

///
/// Queue admission, not page delivery. Status: 0 refused, 1 seat applied,
/// 2 queued, 3 partially queued. Guest IDs are in dispatch order; regular
/// input does not generate guest receipt IDs.
///
/*--cef(source=library,added=experimental)--*/
class AlloyInputResult : public virtual CefBaseRefCounted {
 public:
  ///
  /// Admission status (see above).
  ///
  /*--cef()--*/
  virtual int GetStatus() = 0;
  ///
  /// Return the number of queued guest interaction IDs.
  ///
  /*--cef()--*/
  virtual size_t GetInteractionCount() = 0;
  ///
  /// Return the ordered ID at index, or zero if absent.
  ///
  /*--cef()--*/
  virtual uint64_t GetInteractionId(size_t index) = 0;
};

///
/// Translate Linux seat input once, in the application process. Feed, repeat
/// and destruction are serialized by the caller on one app sequence. No
/// CefInitialize is required for a seat using only guest targets.
///
/*--cef(source=library,added=experimental)--*/
class AlloyInputSeat : public virtual CefBaseRefCounted {
 public:
  ///
  /// Apply one event. Seat-wide updates and repeat ticks take a null target.
  /// Targeted input carries the app's own monotonic capture time in us.
  ///
  /*--cef(optional_param=target)--*/
  virtual CefRefPtr<AlloyInputResult> Feed(CefRefPtr<AlloyInputTarget> target,
                                         CefRefPtr<AlloyRawInput> event) = 0;
  ///
  /// Return the next app-monotonic repeat deadline, or zero if none. At the
  /// deadline, feed a repeat tick with the actual monotonic time. Never catch
  /// up a stalled loop by replaying a burst of missed repeats.
  ///
  /*--cef()--*/
  virtual uint64_t GetRepeatDeadlineUs() = 0;
};

///
/// Create an independent Linux seat.
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyInputSeat> AlloyCreateInputSeat();
///
/// Create a regular OSR target on CEF UI. |surface_in_view| is the presented
/// surface rectangle in view DIP. Hold until retiring the presentation epoch.
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyInputTarget> AlloyCreateBrowserInputTarget(
    CefRefPtr<CefBrowserHost> host, const CefRect& surface_in_view);
///
/// Bind to the supplied presented frame's identity, not the latest frame.
/// Does not retain the frame or its pixels.
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyInputTarget> AlloyCreateGuestInputTarget(
    CefRefPtr<AlloyGuestStream> stream, CefRefPtr<AlloyGuestFrame> frame);
///
/// Copy an XKB v1 keymap (with or without its trailing NUL).
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyRawInput> AlloyInputKeymap(const void* bytes, size_t size);
///
/// Compositor modifier snapshot.
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyRawInput> AlloyInputModifiers(uint32_t depressed, uint32_t latched,
                                           uint32_t locked, uint32_t group);
///
/// An evdev key transition. Only real presses/releases, never repeat here.
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyRawInput> AlloyInputKey(const CefString& source, uint64_t time_us,
                                     uint32_t key, bool down);
///
/// Pointer position, action: 0 enter, 1 move, 2 leave.
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyRawInput> AlloyInputMotion(const CefString& source, uint64_t time_us,
                                        int action, double x, double y);
///
/// An evdev button transition at a position in the presented surface.
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyRawInput> AlloyInputButton(const CefString& source, uint64_t time_us,
                                        uint32_t button, bool down, double x, double y);
///
/// One axis frame. Source: 0 wheel, 1 finger, 2 continuous, 3 wheel tilt,
/// 4 unknown. Positive Wayland delta is down/right; value120, when supplied,
/// replaces a paired continuous delta on that axis for wheel and tilt.
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyRawInput> AlloyInputAxis(const CefString& source, uint64_t time_us,
    int axis_source, double x, double y, double dx, bool has_x120, int x120,
    bool stop_x, double dy, bool has_y120, int y120, bool stop_y);
///
/// An app focus transition, or a native capture loss with focus unchanged.
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyRawInput> AlloyInputFocus(const CefString& source, uint64_t time_us,
                                       bool focused, bool capture_lost);
///
/// Repeat rate in events/s (zero disables it) and delay in milliseconds.
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyRawInput> AlloyInputRepeat(int rate, int delay_ms);
///
/// Repeat timer wakeup on the seat sequence.
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyRawInput> AlloyInputRepeatTick(uint64_t time_us);
#endif
#endif  // CEF_INCLUDE_ALLOY_ALLOY_INPUT_H_
