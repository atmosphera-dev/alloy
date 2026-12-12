// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef ALLOY_INCLUDE_ALLOY_GUEST_MEDIA_H_
#define ALLOY_INCLUDE_ALLOY_GUEST_MEDIA_H_
#pragma once
#include "include/cef_base.h"
#if CEF_API_ADDED(CEF_EXPERIMENTAL)
///
/// EXPERIMENTAL: Linux transport-owned dma-buf storage. Retain this object while
/// using an exported plane. Handles returned by Copy* are new CLOEXEC descriptors
/// owned by the app; descriptor numbers are never resource identity. Wait/import
/// the acquire sync_file before reading. Every asynchronous GPU consumer adds its
/// release sync_file before dropping its reference. The producer cannot reuse the
/// slot until the final reference AND all submitted fences retire. No app fence
/// is waited on a native paint callback. Retained buffers survive session close.
/// The accepted output is ARGB8888, premultiplied alpha, sRGB, upper-left origin.
///
/*--cef(source=library,added=experimental)--*/
class AlloyGuestGpuBuffer : public virtual CefBaseRefCounted {
 public:
  ///
  /// Return the Linux render-node device identity, not its pathname or FD.
  ///
  /*--cef()--*/
  virtual uint64_t GetAdapterDevice() = 0;
  ///
  /// Return the negotiated DRM fourcc (ARGB8888).
  ///
  /*--cef()--*/
  virtual uint32_t GetDrmFormat() = 0;
  ///
  /// Return the DRM modifier applying to all planes.
  ///
  /*--cef()--*/
  virtual uint64_t GetModifier() = 0;
  ///
  /// Return the number of native planes, including modifier auxiliary planes.
  ///
  /*--cef()--*/
  virtual size_t GetPlaneCount() = 0;
  ///
  /// Return the plane stride, or zero for an invalid plane.
  ///
  /*--cef()--*/
  virtual uint32_t GetPlaneStride(size_t plane) = 0;
  ///
  /// Return the plane's byte offset, or zero for an invalid plane.
  ///
  /*--cef()--*/
  virtual uint64_t GetPlaneOffset(size_t plane) = 0;
  ///
  /// Duplicate a native plane FD, or return -1. The app closes the duplicate.
  ///
  /*--cef()--*/
  virtual int CopyPlaneHandle(size_t plane) = 0;
  ///
  /// Duplicate the acquire sync_file FD, or return -1. The app closes it.
  ///
  /*--cef()--*/
  virtual int CopyAcquireFence() = 0;
  ///
  /// Duplicate and register one consumer's release sync_file. False means the
  /// FD is invalid, not a sync_file, or duplication failed. No ownership of the
  /// caller's FD is transferred. Failed GPU work never authorizes slot reuse.
  /// Thread-safe. Call before dropping the consumer's retained reference.
  ///
  /*--cef()--*/
  virtual bool AddReleaseFence(int fence_fd) = 0;
};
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
  /// Attach once, including to an already audible page. The app chooses rate, layout,
  /// packet size, slot count and byte budget. Native Chromium format validation
  /// applies. Capacity exhaustion reports gaps; capture never waits or spills.
  /// False means unqueued; OnStreamState("configured", ...) confirms admission.
  ///
  /*--cef()--*/
  virtual bool Start(CefRefPtr<AlloyGuestMediaHandler> handler,
                      int sample_rate, int channel_layout, int frames_per_packet,
                      uint32_t packet_slots, uint64_t byte_budget) = 0;
  ///
  /// Queue a four-timestamp exchange. Repeat to tighten uncertainty or after a
  /// clock/device discontinuity. Completion arrives through OnClockSample.
  ///
  /*--cef()--*/
  virtual bool SynchronizeClock() = 0;
  ///
  /// Return app-monotonic microseconds in the domain used by clock exchanges
  /// and app input capture. No CEF initialization or app message pump is needed.
  ///
  /*--cef()--*/
  virtual uint64_t GetAppTimeUs() = 0;
};
#endif
#endif
