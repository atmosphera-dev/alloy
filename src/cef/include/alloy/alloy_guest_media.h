// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef ALLOY_INCLUDE_ALLOY_GUEST_MEDIA_H_
#define ALLOY_INCLUDE_ALLOY_GUEST_MEDIA_H_
#pragma once
#include "include/alloy/alloy_gpu.h"
#include "include/cef_base.h"
#if CEF_API_ADDED(CEF_EXPERIMENTAL)
///
/// EXPERIMENTAL: Immutable planar IEEE float32 little-endian PCM. Retain separate
/// presentation and recorder references. Final release returns the original
/// owner's slot asynchronously. Samples remain readable after session closure.
/// Sample positions restart only with a new source generation; gaps are explicit.
///
/*--cef(source=library,added=experimental)--*/
class AlloyGuestAudioPacket : public virtual CefBaseRefCounted {
 public:
  ///
  /// Return the original view ID.
  ///
  /*--cef()--*/
  virtual uint64_t GetViewId() = 0;
  ///
  /// Return the original document ID.
  ///
  /*--cef()--*/
  virtual uint64_t GetDocumentId() = 0;
  ///
  /// Return the capture-source epoch, retired by navigation, restart or clock discontinuity.
  ///
  /*--cef()--*/
  virtual uint64_t GetGeneration() = 0;
  ///
  /// Return the attempted packet sequence, including transport/pool losses.
  ///
  /*--cef()--*/
  virtual uint64_t GetSequence() = 0;
  ///
  /// Return the first sample position per channel in this source generation.
  ///
  /*--cef()--*/
  virtual uint64_t GetFirstSample() = 0;
  ///
  /// Return cumulative lost frames per channel, including native reported gaps.
  ///
  /*--cef()--*/
  virtual uint64_t GetDroppedFrames() = 0;
  ///
  /// Return session-monotonic microseconds for the first sample's original reference time.
  ///
  /*--cef()--*/
  virtual uint64_t GetReferenceTimeUs() = 0;
  ///
  /// Return original Chromium audio TimeTicks in microseconds, never Unix epoch time.
  ///
  /*--cef()--*/
  virtual int64_t GetSourceTimeUs() = 0;
  ///
  /// Return original native glitch duration preceding this packet, in microseconds.
  ///
  /*--cef()--*/
  virtual uint64_t GetGapTimeUs() = 0;
  ///
  /// Return samples per second per channel.
  ///
  /*--cef()--*/
  virtual int GetSampleRate() = 0;
  ///
  /// Return channel count.
  ///
  /*--cef()--*/
  virtual int GetChannels() = 0;
  ///
  /// Return the cef_channel_layout_t value.
  ///
  /*--cef()--*/
  virtual int GetChannelLayout() = 0;
  ///
  /// Return sample frames per channel in this packet.
  ///
  /*--cef()--*/
  virtual int GetFrames() = 0;
  ///
  /// Return the complete tightly packed planar sample size in bytes.
  ///
  /*--cef()--*/
  virtual size_t GetByteSize() = 0;
  ///
  /// Copy up to |buffer_size| bytes from |offset| into app memory. All samples
  /// of channel zero precede channel one, with GetFrames samples per channel.
  /// Return bytes copied; zero means invalid buffer/offset. Thread-safe.
  ///
  /*--cef()--*/
  virtual size_t ReadSamples(void* buffer, size_t buffer_size, size_t offset) = 0;
};
///
/// EXPERIMENTAL: PCM and clock callbacks on one separate serialized media
/// sequence. A stalled app cannot block native audio/UI or session control.
///
/*--cef(source=client,added=experimental)--*/
class AlloyGuestMediaHandler : public virtual CefBaseRefCounted {
 public:
  ///
  /// A copied original-source packet, not callback-arrival synchronization.
  ///
  /*--cef()--*/
  virtual void OnAudioPacket(CefRefPtr<AlloyGuestAudioPacket> packet) = 0;
  ///
  /// Observe configured, started, stopped or error state of the capture source.
  /// Backlogged packets retain their original time/generation. This is live
  /// state, not a retained history. No state enables native guest speakers.
  ///
  /*--cef()--*/
  virtual void OnStreamState(const CefString& state, uint64_t dropped_frames) = 0;
  ///
  /// Clock exchange result: guest_us = app_us + |offset_us|, with the reported
  /// uncertainty bound. Incompatible intervals increment |generation|. Schedule
  /// video using the app playback device's presentation clock, not arrival time.
  /// Generation zero explicitly retires a failed/cancelled exchange; it is not
  /// a mapping. Final OnClosed retires any exchanges still pending at shutdown.
  ///
  /*--cef()--*/
  virtual void OnClockSample(int64_t offset_us, uint64_t uncertainty_us,
                             uint64_t generation) = 0;
  ///
  /// Explicit failure/unavailability, never a native output fallback.
  ///
  /*--cef()--*/
  virtual void OnUnavailable() = 0;
  ///
  /// Final media callback after pending work is retired. Retained packets remain valid.
  ///
  /*--cef()--*/
  virtual void OnClosed() = 0;
};
///
/// EXPERIMENTAL: App-only PCM and the session reference clock. Obtained through
/// AlloyGuestView::GetMedia, under the existing ordered session/resource lanes.
/// This capability currently supplies PCM/CPU timing, not GPU transport.
///
/*--cef(source=library,added=experimental)--*/
class AlloyGuestMedia : public virtual CefBaseRefCounted {
 public:
  ///
  /// Start the capture, including of an already audible page. The app chooses rate,
  /// layout, packet size, slot count and byte budget. Native Chromium format validation
  /// applies. Capacity exhaustion reports gaps; capture never waits or spills.
  /// False means unqueued, also while a capture runs; OnStreamState("configured", ...)
  /// confirms admission. After Stop() it can be called again, with any format. From
  /// then on |handler| gets every callback, as after Attach().
  ///
  /*--cef()--*/
  virtual bool Start(CefRefPtr<AlloyGuestMediaHandler> handler,
                      int sample_rate, int channel_layout, int frames_per_packet,
                      uint32_t packet_slots, uint64_t byte_budget) = 0;
  ///
  /// Queue a four-timestamp exchange. It needs a handler, from Attach() or Start(),
  /// but no capture. Repeat to tighten uncertainty or after a clock/device
  /// discontinuity. Completion arrives through OnClockSample.
  ///
  /*--cef()--*/
  virtual bool SynchronizeClock() = 0;
  ///
  /// Return app-monotonic microseconds in the domain used by clock exchanges
  /// and app input capture. No CEF initialization or app message pump is needed.
  ///
  /*--cef()--*/
  virtual uint64_t GetAppTimeUs() = 0;
  ///
  /// End the capture that Start() began, as often as wanted, also while the page
  /// plays. The page plays on, unheard. No packet comes any more, but for one whose
  /// OnAudioPacket was already under way on the media sequence. The guest then ends its
  /// native capture and OnStreamState("stopped", ...) says so, unless a new Start()
  /// came first; after that none comes at all. Packets that the app holds stay
  /// readable. The clock goes on, and so does the sequence of a later capture. False
  /// when no capture runs or the view has closed; that is no error.
  ///
  /*--cef()--*/
  virtual bool Stop() = 0;
  ///
  /// Give the view's media |handler| without starting the capture, for example to
  /// compare clocks only. It gets every callback from here on, in place of an
  /// earlier one, which then hears nothing more, OnClosed neither. False when the
  /// view has closed.
  ///
  /*--cef()--*/
  virtual bool Attach(CefRefPtr<AlloyGuestMediaHandler> handler) = 0;
};
#endif
#endif
