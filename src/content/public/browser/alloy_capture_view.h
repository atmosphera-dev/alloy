// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CONTENT_PUBLIC_BROWSER_ALLOY_CAPTURE_VIEW_H_
#define CONTENT_PUBLIC_BROWSER_ALLOY_CAPTURE_VIEW_H_

#include "content/common/content_export.h"

namespace content {
class WebContents;

// The embedder has decided to close `view`. Ends every capture kind of the view
// as view-closed before its renderer or documents go away. Idempotent.
CONTENT_EXPORT void CloseAlloyCaptureView(WebContents& view);

}  // namespace content

#endif  // CONTENT_PUBLIC_BROWSER_ALLOY_CAPTURE_VIEW_H_
