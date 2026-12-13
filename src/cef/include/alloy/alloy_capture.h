// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef ALLOY_INCLUDE_ALLOY_CAPTURE_H_
#define ALLOY_INCLUDE_ALLOY_CAPTURE_H_
#pragma once

#include <vector>

#include "include/alloy/alloy_guest_session.h"
#include "include/cef_base.h"
#include "include/cef_browser.h"

// App-supplied microphone, camera and display capture for regular and guest
// views. Alloy never opens a capture device and has no native fallback.
// Microphone and display audio: 48000 Hz, 1 or 2 channels, float32
// little-endian, interleaved. Times are CLOCK_MONOTONIC microseconds, the
// domain of AlloyGuestMedia::GetAppTimeUs(). Every library method is
// callable from any thread; its effects are queued. Provider callbacks run on
// one sequence per binding and are never re-entered on the same stack.
#if CEF_API_ADDED(CEF_EXPERIMENTAL)

class AlloyCaptureFrame;

///
/// EXPERIMENTAL: One capture device of the app's catalog: an immutable
/// description once passed to AlloyCaptureBinding::SetDevices. The ID is the
/// app's stable ID; pages never see it (Chromium salts the page's deviceId
/// and groupId).
///
/*--cef(source=library,added=experimental)--*/
class AlloyCaptureDevice : public virtual CefBaseRefCounted {
 public:
  ///
  /// Return the device kind (microphone or camera).
  ///
  /*--cef(default_retval=ALLOY_CAPTURE_KIND_MICROPHONE)--*/
  virtual alloy_capture_kind_t GetKind() = 0;
  ///
  /// Return the app's device ID.
  ///
  /*--cef()--*/
  virtual CefString GetId() = 0;
  ///
  /// Return the label shown to the page.
  ///
  /*--cef()--*/
  virtual CefString GetLabel() = 0;
  ///
  /// Return the app's group ID.
  ///
  /*--cef()--*/
  virtual CefString GetGroupId() = 0;
  ///
  /// Add a microphone format: |sample_rate| must be 48000 and |channels| 1
  /// or 2. False for another kind, a frozen device or an invalid format.
  ///
  /*--cef()--*/
  virtual bool AddAudioFormat(int sample_rate, int channels) = 0;
  ///
  /// Add a camera format. False for another kind, a frozen device or an
  /// invalid format.
  ///
  /*--cef()--*/
  virtual bool AddVideoFormat(int width,
                              int height,
                              float frame_rate,
                              alloy_capture_pixel_format_t pixel_format) = 0;
};

///
/// EXPERIMENTAL: The app's answer to a request, built before Allow.
///
/*--cef(source=library,added=experimental)--*/
class AlloyCaptureSelection : public virtual CefBaseRefCounted {
 public:
  ///
  /// Choose the catalog device for a microphone or camera kind. The app may
  /// choose a device other than the page asked for, unless the request is
  /// exact. False for another kind.
  ///
  /*--cef()--*/
  virtual bool SelectDevice(alloy_capture_kind_t kind,
                            const CefString& device_id) = 0;
  ///
  /// Choose the display source: |source_id| is the app's opaque ID for it
  /// (such as a PipeWire node). |with_audio| grants display audio of the
  /// same source.
  ///
  /*--cef()--*/
  virtual bool SelectDisplay(const CefString& source_id,
                             const CefString& label,
                             alloy_capture_display_surface_t surface,
                             bool with_audio) = 0;
};

///
/// EXPERIMENTAL: One page request. Exactly one answer is consumed; an
/// invalid selection returns false and doesn't consume it. If the last app
/// reference to an unanswered request drops, it is denied.
///
/*--cef(source=library,added=experimental)--*/
class AlloyCaptureRequest : public virtual CefBaseRefCounted {
 public:
  ///
  /// Return the request ID.
  ///
  /*--cef()--*/
  virtual uint64_t GetId() = 0;
  ///
  /// Return the ID of the requesting frame's document.
  ///
  /*--cef()--*/
  virtual uint64_t GetDocumentId() = 0;
  ///
  /// Return the requesting origin.
  ///
  /*--cef()--*/
  virtual CefString GetRequestingOrigin() = 0;
  ///
  /// Return the main frame's origin.
  ///
  /*--cef()--*/
  virtual CefString GetEmbeddingOrigin() = 0;
  ///
  /// True when the main frame asked.
  ///
  /*--cef()--*/
  virtual bool IsMainFrame() = 0;
  ///
  /// True when the request had a user gesture.
  ///
  /*--cef()--*/
  virtual bool HasUserGesture() = 0;
  ///
  /// Return the requested kinds, a mask of alloy_capture_kind_t values.
  ///
  /*--cef()--*/
  virtual uint32_t GetKindsMask() = 0;
  ///
  /// Return the app's catalog IDs the page asked for, for |kind|, the page's
  /// choice first; empty if unconstrained.
  ///
  /*--cef()--*/
  virtual void GetRequestedDeviceIds(alloy_capture_kind_t kind,
                                     std::vector<CefString>& device_ids) = 0;
  ///
  /// True when the page requires exactly the requested devices.
  ///
  /*--cef()--*/
  virtual bool IsExact() = 0;
  ///
  /// Return the catalog generation the page saw.
  ///
  /*--cef()--*/
  virtual uint64_t GetCatalogGeneration() = 0;
  ///
  /// True when a display request also asked for audio.
  ///
  /*--cef()--*/
  virtual bool IsDisplayAudioRequested() = 0;
  ///
  /// Return the page's preferred display surface, if any.
  ///
  /*--cef(default_retval=ALLOY_CAPTURE_DISPLAY_SURFACE_NONE)--*/
  virtual alloy_capture_display_surface_t GetPreferredDisplaySurface() = 0;
  ///
  /// Allow with |selection|. getUserMedia with microphone and camera grants
  /// both or must be denied; getDisplayMedia may grant video without audio.
  ///
  /*--cef()--*/
  virtual bool Allow(CefRefPtr<AlloyCaptureSelection> selection) = 0;
  ///
  /// Deny the request.
  ///
  /*--cef()--*/
  virtual void Deny() = 0;
};

///
/// EXPERIMENTAL: One microphone or display audio stream. It starts pending:
/// answer with Started or Fail, exactly once.
///
/*--cef(source=library,added=experimental)--*/
class AlloyCaptureAudioStream : public virtual CefBaseRefCounted {
 public:
  ///
  /// Return the stream ID, the only identity to key streams by.
  ///
  /*--cef()--*/
  virtual uint64_t GetId() = 0;
  ///
  /// Return the stream kind (microphone or display audio).
  ///
  /*--cef(default_retval=ALLOY_CAPTURE_KIND_MICROPHONE)--*/
  virtual alloy_capture_kind_t GetKind() = 0;
  ///
  /// Return the catalog device ID or the display source ID.
  ///
  /*--cef()--*/
  virtual CefString GetSourceId() = 0;
  ///
  /// Return the request ID, zero for a start that reused a grant.
  ///
  /*--cef()--*/
  virtual uint64_t GetRequestId() = 0;
  ///
  /// Return the document ID.
  ///
  /*--cef()--*/
  virtual uint64_t GetDocumentId() = 0;
  ///
  /// Return the requested channel count.
  ///
  /*--cef()--*/
  virtual int GetChannels() = 0;
  ///
  /// The stream is ready: |channels| must be the requested count and
  /// |capacity| 8-64 packets of 10 ms. Invalid arguments return false and
  /// don't consume the pending start.
  ///
  /*--cef()--*/
  virtual bool Started(int channels, uint32_t capacity) = 0;
  ///
  /// The start failed, or a live stream's device failed (the stream ends
  /// DEVICE_ERROR and the grant stays).
  ///
  /*--cef()--*/
  virtual bool Fail(alloy_capture_start_failure_t reason) = 0;
  ///
  /// Write up to 8192 interleaved frames, all or nothing, stamped with the
  /// acoustic capture time of the first frame. Never blocks.
  ///
  /*--cef(default_retval=ALLOY_CAPTURE_WRITE_ENDED,optional_param=interleaved)--*/
  virtual alloy_capture_write_result_t Write(const void* interleaved,
                                             size_t frames,
                                             uint64_t first_sample_time_us,
                                             uint32_t frames_lost_before) = 0;
  ///
  /// The user or app stops the stream: it ends REVOKED and the document's
  /// grant for the device is revoked.
  ///
  /*--cef()--*/
  virtual void End() = 0;
  ///
  /// A hardware mute or privacy switch: the page sees onmute at once.
  ///
  /*--cef()--*/
  virtual void SetMuted(bool muted) = 0;
  ///
  /// True once the stream has ended (before OnStreamEnded may run).
  ///
  /*--cef()--*/
  virtual bool IsEnded() = 0;
};

///
/// EXPERIMENTAL: One camera or display video stream. It starts pending:
/// answer with Started or Fail, exactly once.
///
/*--cef(source=library,added=experimental)--*/
class AlloyCaptureVideoStream : public virtual CefBaseRefCounted {
 public:
  ///
  /// Return the stream ID, the only identity to key streams by.
  ///
  /*--cef()--*/
  virtual uint64_t GetId() = 0;
  ///
  /// Return the stream kind (camera or display video).
  ///
  /*--cef(default_retval=ALLOY_CAPTURE_KIND_MICROPHONE)--*/
  virtual alloy_capture_kind_t GetKind() = 0;
  ///
  /// Return the catalog device ID or the display source ID.
  ///
  /*--cef()--*/
  virtual CefString GetSourceId() = 0;
  ///
  /// Return the request ID, zero for a start that reused a grant.
  ///
  /*--cef()--*/
  virtual uint64_t GetRequestId() = 0;
  ///
  /// Return the document ID.
  ///
  /*--cef()--*/
  virtual uint64_t GetDocumentId() = 0;
  ///
  /// Return the requested camera format (zero for display).
  ///
  /*--cef()--*/
  virtual int GetWidth() = 0;
  ///
  /// Return the requested height.
  ///
  /*--cef()--*/
  virtual int GetHeight() = 0;
  ///
  /// Return the requested frame rate.
  ///
  /*--cef()--*/
  virtual float GetFrameRate() = 0;
  ///
  /// Return the requested pixel format.
  ///
  /*--cef(default_retval=ALLOY_CAPTURE_PIXEL_FORMAT_NONE)--*/
  virtual alloy_capture_pixel_format_t GetPixelFormat() = 0;
  ///
  /// The stream is ready with |capacity| 2-8 frames. A camera must start in
  /// exactly the requested format; a display in any valid one. Invalid
  /// arguments return false and don't consume the pending start.
  ///
  /*--cef()--*/
  virtual bool Started(int width,
                       int height,
                       float frame_rate,
                       alloy_capture_pixel_format_t pixel_format,
                       uint32_t capacity) = 0;
  ///
  /// The start failed, or a live stream's device failed.
  ///
  /*--cef()--*/
  virtual bool Fail(alloy_capture_start_failure_t reason) = 0;
  ///
  /// Return a free frame slot, or null when every slot is busy or the
  /// stream has ended. Display frames may change size and format; camera
  /// frames use the device's formats.
  ///
  /*--cef()--*/
  virtual CefRefPtr<AlloyCaptureFrame> AcquireFrame(
      int width,
      int height,
      alloy_capture_pixel_format_t pixel_format) = 0;
  ///
  /// The user or app stops the stream: it ends REVOKED, and a camera's
  /// grant is revoked.
  ///
  /*--cef()--*/
  virtual void End() = 0;
  ///
  /// A privacy shutter: the page sees onmute at once.
  ///
  /*--cef()--*/
  virtual void SetMuted(bool muted) = 0;
  ///
  /// True once the stream has ended.
  ///
  /*--cef()--*/
  virtual bool IsEnded() = 0;
};

///
/// EXPERIMENTAL: One video frame slot, written by copy and submitted once.
/// Releasing an unsubmitted frame returns the slot.
///
/*--cef(source=library,added=experimental)--*/
class AlloyCaptureFrame : public virtual CefBaseRefCounted {
 public:
  ///
  /// Return the slot's plane count.
  ///
  /*--cef()--*/
  virtual size_t GetPlaneCount() = 0;
  ///
  /// Return a plane's stride, or zero for an invalid plane.
  ///
  /*--cef()--*/
  virtual size_t GetPlaneStride(size_t plane) = 0;
  ///
  /// Copy |rows| rows of |row_bytes| from |data|, |src_stride| apart, into
  /// |plane|.
  ///
  /*--cef()--*/
  virtual bool WritePlane(size_t plane,
                          const void* data,
                          size_t src_stride,
                          size_t row_bytes,
                          size_t rows) = 0;
  ///
  /// Set the capture time.
  ///
  /*--cef()--*/
  virtual void SetCaptureTimeUs(uint64_t capture_time_us) = 0;
  ///
  /// Set the NV12 color space (BT.709 limited by default).
  ///
  /*--cef()--*/
  virtual void SetColorSpace(alloy_capture_color_space_t color_space) = 0;
  ///
  /// Submit the frame, once.
  ///
  /*--cef(default_retval=ALLOY_CAPTURE_WRITE_ENDED)--*/
  virtual alloy_capture_write_result_t Submit() = 0;
};

///
/// EXPERIMENTAL: The app's playout reference for echo cancellation, one per
/// output device, shared by any number of bindings. Microphone streams only.
///
/*--cef(source=library,added=experimental)--*/
class AlloyPlayoutReference : public virtual CefBaseRefCounted {
 public:
  ///
  /// Write what will be heard: interleaved float32 frames with the time the
  /// first is heard. |flags| is a mask of alloy_playout_flags_t.
  ///
  /*--cef(default_retval=ALLOY_CAPTURE_WRITE_ENDED,optional_param=interleaved)--*/
  virtual alloy_capture_write_result_t Write(const void* interleaved,
                                             size_t frames,
                                             uint64_t audible_time_us,
                                             uint32_t flags) = 0;
  ///
  /// The output device changed.
  ///
  /*--cef()--*/
  virtual void Reset() = 0;
};

///
/// EXPERIMENTAL: One view's capture binding. Only Unbind or the view closing
/// unbinds; releasing references doesn't.
///
/*--cef(source=library,added=experimental)--*/
class AlloyCaptureBinding : public virtual CefBaseRefCounted {
 public:
  ///
  /// Pending requests end CANCELLED/UNBOUND, streams UNBOUND, grants are
  /// dropped, then OnUnbound runs. Idempotent.
  ///
  /*--cef()--*/
  virtual void Unbind() = 0;
  ///
  /// The whole catalog for |kind|; the first device is the default. False,
  /// with nothing changed, for duplicate or empty IDs or unknown formats.
  /// Removed devices end their streams DEVICE_REMOVED and drop their grants.
  ///
  /*--cef()--*/
  virtual bool SetDevices(alloy_capture_kind_t kind,
                          const std::vector<CefRefPtr<AlloyCaptureDevice>>&
                              devices) = 0;
  ///
  /// Revoke the document's grants for the kinds in |kinds_mask|, even
  /// while idle; affected streams end REVOKED.
  ///
  /*--cef()--*/
  virtual void RevokeGrants(uint64_t document_id, uint32_t kinds_mask) = 0;
  ///
  /// The echo reference of this binding's microphone streams; null returns
  /// them to the native reference (regular views) or none (guest views).
  ///
  /*--cef(optional_param=reference)--*/
  virtual void SetPlayoutReference(
      CefRefPtr<AlloyPlayoutReference> reference) = 0;
};

///
/// EXPERIMENTAL: The app's capture provider for one binding.
///
/*--cef(source=client,added=experimental)--*/
class AlloyCaptureProvider : public virtual CefBaseRefCounted {
 public:
  ///
  /// A page request to answer with Allow or Deny.
  ///
  /*--cef()--*/
  virtual void OnCaptureRequest(CefRefPtr<AlloyCaptureRequest> request) = 0;
  ///
  /// The request's outcome, exactly once, also after Allow or Deny.
  /// |cancel_reason| applies to CANCELLED.
  ///
  /*--cef()--*/
  virtual void OnCaptureRequestEnded(
      uint64_t request_id,
      alloy_capture_request_outcome_t outcome,
      alloy_capture_end_reason_t cancel_reason) = 0;
  ///
  /// A microphone or display audio stream to start.
  ///
  /*--cef()--*/
  virtual void OnAudioStreamStart(
      CefRefPtr<AlloyCaptureAudioStream> stream) = 0;
  ///
  /// A camera or display video stream to start.
  ///
  /*--cef()--*/
  virtual void OnVideoStreamStart(
      CefRefPtr<AlloyCaptureVideoStream> stream) = 0;
  ///
  /// A display stream needs a frame (a static screen): submit the current
  /// picture.
  ///
  /*--cef()--*/
  virtual void OnRefreshRequested(uint64_t stream_id) = 0;
  ///
  /// The stream ended, exactly once.
  ///
  /*--cef()--*/
  virtual void OnStreamEnded(uint64_t stream_id,
                             alloy_capture_end_reason_t reason) = 0;
  ///
  /// Last, after every request and stream ending. Alloy then releases the
  /// provider.
  ///
  /*--cef()--*/
  virtual void OnUnbound(alloy_capture_end_reason_t reason) = 0;
};

///
/// EXPERIMENTAL: Bind |provider| to a regular browser view. Null when the
/// view is invalid or already bound. Popups don't inherit the binding.
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyCaptureBinding> AlloyCaptureBindBrowser(
    CefRefPtr<CefBrowser> browser,
    CefRefPtr<AlloyCaptureProvider> provider);

///
/// EXPERIMENTAL: Bind |provider| to a guest view. Null when the view is
/// invalid, already bound or capture is unavailable. No CefInitialize is
/// needed.
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyCaptureBinding> AlloyCaptureBindGuestView(
    CefRefPtr<AlloyGuestView> view,
    CefRefPtr<AlloyCaptureProvider> provider);

///
/// EXPERIMENTAL: Create a microphone or camera device description. Null for
/// another kind or an empty ID.
///
/*--cef(added=experimental,optional_param=label,optional_param=group_id)--*/
CefRefPtr<AlloyCaptureDevice> AlloyCreateCaptureDevice(
    alloy_capture_kind_t kind,
    const CefString& id,
    const CefString& label,
    const CefString& group_id);

///
/// EXPERIMENTAL: Create an empty selection.
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyCaptureSelection> AlloyCreateCaptureSelection();

///
/// EXPERIMENTAL: Create a playout reference: |sample_rate| 48000, |channels|
/// 1 or 2. Null otherwise.
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyPlayoutReference> AlloyCreatePlayoutReference(int sample_rate,
                                                             int channels);

#endif  // CEF_API_ADDED(CEF_EXPERIMENTAL)
#endif  // ALLOY_INCLUDE_ALLOY_CAPTURE_H_
