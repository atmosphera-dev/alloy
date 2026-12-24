// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef ALLOY_INCLUDE_ALLOY_GPU_H_
#define ALLOY_INCLUDE_ALLOY_GPU_H_
#pragma once

#include "include/cef_base.h"
#include "include/cef_browser.h"

#if CEF_API_ADDED(CEF_EXPERIMENTAL)
///
/// EXPERIMENTAL: Platform-neutral retainable GPU frame lease used by both
/// regular in-process OSR bindings and guest views. On Linux this wraps
/// transport-owned or binding-owned dma-buf storage. Retain this object while
/// using an exported plane. Handles returned by Copy* are new CLOEXEC
/// descriptors owned by the app; descriptor numbers are never resource
/// identity. Wait/import the acquire sync_file before reading. Every
/// asynchronous GPU consumer adds its release sync_file before dropping its
/// reference. The producer cannot reuse the slot until the final reference AND
/// all submitted fences retire. No app fence is waited on a native paint
/// callback. Retained buffers survive view/session close. Accepted output is
/// ARGB8888, premultiplied alpha, sRGB, upper-left origin.
///
/*--cef(source=library,added=experimental)--*/
class AlloyGpuBuffer : public virtual CefBaseRefCounted {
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
/// EXPERIMENTAL: One immutable regular in-process OSR frame. CPU storage is
/// premultiplied BGRA8, sRGB, upper-left origin. GPU storage is a retainable
/// AlloyGpuBuffer lease with GetStride() == 0 and ReadPixels() == 0 (never a
/// hidden CPU readback). Retain this object past OnFrame if presenting on a
/// separate render thread. ReadPixels is thread-safe after unbind/close.
///
/*--cef(source=library,added=experimental)--*/
class AlloyOsrFrame : public virtual CefBaseRefCounted {
 public:
  ///
  /// Return the retainable GPU lease, or NULL for CPU pixel storage.
  ///
  /*--cef()--*/
  virtual CefRefPtr<AlloyGpuBuffer> GetGpuBuffer() = 0;
  ///
  /// Return zero for PET_VIEW or one for PET_POPUP.
  ///
  /*--cef()--*/
  virtual uint64_t GetSurface() = 0;
  ///
  /// Return the capture sequence for this surface, including dropped paints.
  ///
  /*--cef()--*/
  virtual uint64_t GetSequence() = 0;
  ///
  /// Return cumulative dropped frames on this surface.
  ///
  /*--cef()--*/
  virtual uint64_t GetDroppedCount() = 0;
  ///
  /// Return Chromium capture-relative frame timestamp in microseconds, or zero
  /// when unavailable (for example direct software draw).
  ///
  /*--cef()--*/
  virtual int64_t GetSourceTimeUs() = 0;
  ///
  /// Return physical pixel width.
  ///
  /*--cef()--*/
  virtual int GetWidth() = 0;
  ///
  /// Return physical pixel height.
  ///
  /*--cef()--*/
  virtual int GetHeight() = 0;
  ///
  /// Return row stride in bytes (width * 4 for CPU, zero for GPU).
  ///
  /*--cef()--*/
  virtual size_t GetStride() = 0;
  ///
  /// Return total frame credit in bytes (conservative plane extents for GPU).
  ///
  /*--cef()--*/
  virtual size_t GetByteSize() = 0;
  ///
  /// Copy up to |buffer_size| bytes starting at |offset| into |buffer|. Returns
  /// zero for GPU frames or invalid buffer/offset; never performs GPU readback.
  ///
  /*--cef()--*/
  virtual size_t ReadPixels(void* buffer, size_t buffer_size, size_t offset) = 0;
};

///
/// EXPERIMENTAL: Callbacks for a regular OSR GPU frame binding, delivered on a
/// dedicated serialized sequence per binding. A slow consumer drops new frames
/// rather than blocking CEF UI or native paint callbacks.
///
/*--cef(source=client,added=experimental)--*/
class AlloyOsrFrameHandler : public virtual CefBaseRefCounted {
 public:
  ///
  /// Receive one immutable GPU or CPU frame. Check frame->GetGpuBuffer() on
  /// every frame; modes can change without renegotiation.
  ///
  /*--cef()--*/
  virtual void OnFrame(CefRefPtr<AlloyOsrFrame> frame) = 0;
  ///
  /// Report a transition among GPU, CPU fallback, and CPU-only delivery modes.
  /// |reason| is empty when reporting active GPU delivery.
  ///
  /*--cef(optional_param=reason)--*/
  virtual void OnGpuModeChanged(alloy_gpu_frame_mode_t mode,
                                const CefString& reason) = 0;
  ///
  /// Final callback after the binding ends via Unbind() or browser close.
  /// Retained frames and GPU buffers remain valid past this callback.
  ///
  /*--cef(optional_param=reason)--*/
  virtual void OnUnbound(const CefString& reason) = 0;
};

///
/// EXPERIMENTAL: Active regular OSR GPU frame binding. Thread-safe.
///
/*--cef(source=library,added=experimental)--*/
class AlloyOsrFrameBinding : public virtual CefBaseRefCounted {
 public:
  ///
  /// Detach the binding from the browser and stop delivering new frames.
  /// Idempotent. Retained frames remain valid until released.
  ///
  /*--cef()--*/
  virtual void Unbind() = 0;
  ///
  /// Return the current delivery mode for this binding.
  ///
  /*--cef(default_retval=ALLOY_GPU_FRAME_MODE_CPU_ONLY)--*/
  virtual alloy_gpu_frame_mode_t GetGpuMode() = 0;
};

///
/// EXPERIMENTAL: Bind a regular windowless CefBrowser (not a guest runtime) to
/// deliver retainable AlloyOsrFrame leases covering both PET_VIEW and
/// PET_POPUP. |render_node| must match a canonical Linux DRM render node path
/// (/dev/dri/renderDN). |frame_slots| must be in [2, 64] and |byte_budget| must
/// be at least 1 MiB. Returns NULL for invalid arguments, non-OSR browsers,
/// guest runtime browsers, unsupported platforms, or an already bound browser.
/// When headless Ozone and --alloy-headless-render-node match |render_node| and
/// GPU compositing and native copying succeed, delivery starts in GPU mode;
/// otherwise delivery starts in CPU_ONLY mode and emits OnGpuModeChanged.
///
/*--cef(added=experimental)--*/
CefRefPtr<AlloyOsrFrameBinding> AlloyBindBrowserGpuFrames(
    CefRefPtr<CefBrowser> browser,
    CefRefPtr<AlloyOsrFrameHandler> handler,
    const CefString& render_node,
    uint32_t frame_slots,
    uint64_t byte_budget);
#endif  // CEF_API_ADDED(CEF_EXPERIMENTAL)
#endif  // ALLOY_INCLUDE_ALLOY_GPU_H_
