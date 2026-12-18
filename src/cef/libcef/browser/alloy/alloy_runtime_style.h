// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CEF_LIBCEF_BROWSER_ALLOY_ALLOY_RUNTIME_STYLE_H_
#define CEF_LIBCEF_BROWSER_ALLOY_ALLOY_RUNTIME_STYLE_H_

#include "cef/include/internal/cef_types_runtime.h"

namespace alloy {

constexpr bool IsRuntimeStyleSupported(cef_runtime_style_t style,
                                       bool windowless = false) {
  // CEF resolves windowless creation to Alloy regardless of the selector.
  return windowless || style == CEF_RUNTIME_STYLE_ALLOY;
}

}  // namespace alloy

#endif  // CEF_LIBCEF_BROWSER_ALLOY_ALLOY_RUNTIME_STYLE_H_
