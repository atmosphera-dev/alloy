// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CEF_LIBCEF_BROWSER_ALLOY_ALLOY_GPU_IMPL_H_
#define CEF_LIBCEF_BROWSER_ALLOY_ALLOY_GPU_IMPL_H_
#pragma once

#include "cef/include/internal/cef_types.h"
#include "cef/include/internal/cef_types_wrappers.h"

namespace alloy::gpu_impl {

// Internal UI-thread hook installed on AlloyBrowserHostImpl by
// AlloyBindBrowserGpuFrames. Returning true from OnPaint or OnAcceleratedPaint
// indicates the binding owns frame delivery for that paint.
class AlloyOsrFrameInterceptor {
 public:
  virtual ~AlloyOsrFrameInterceptor() = default;
  virtual bool OnPaint(cef_paint_element_type_t type,
                       const void* buffer,
                       int width,
                       int height) = 0;
  virtual bool OnAcceleratedPaint(cef_paint_element_type_t type,
                                  const CefAcceleratedPaintInfo& info) = 0;
  virtual void OnBrowserClosing() = 0;
};

}  // namespace alloy::gpu_impl

#endif  // CEF_LIBCEF_BROWSER_ALLOY_ALLOY_GPU_IMPL_H_
