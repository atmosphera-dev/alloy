// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CONTENT_BROWSER_ALLOY_MICROPHONE_CAPTURE_H_
#define CONTENT_BROWSER_ALLOY_MICROPHONE_CAPTURE_H_

#include <string>
#include <vector>

#include "base/memory/weak_ptr.h"
#include "base/functional/callback_helpers.h"
#include "brave/alloy/guest/capture/microphone_broker.h"
#include "content/common/content_export.h"
#include "content/public/browser/weak_document_ptr.h"
#include "third_party/blink/public/common/mediastream/media_devices.h"

namespace content {
class AlloyMicrophoneDocument;
class RenderFrameHost;
class WebContents;

// Internal to the browser process. The embedder adapter installs the binding
// in the exact WebContents, never in its context, process, or outer view.
CONTENT_EXPORT scoped_refptr<alloy::capture::MicrophoneBroker>
GetOrCreateAlloyMicrophoneBroker(WebContents& view);

// Capture synchronously on UI at Mojo receiver binding. Copies can pass
// through IO, but only UI may resolve them. A stale copy cannot reacquire
// authority even if the same RFH is reused or restored.
class CONTENT_EXPORT AlloyMicrophoneAdmission {
 public:
  explicit AlloyMicrophoneAdmission(RenderFrameHost& frame);
  AlloyMicrophoneAdmission(const AlloyMicrophoneAdmission&);
  AlloyMicrophoneAdmission& operator=(const AlloyMicrophoneAdmission&);
  ~AlloyMicrophoneAdmission();

  RenderFrameHost* GetLiveFrame() const;
  std::vector<alloy::capture::MicrophoneBroker::Entry> Catalog() const;
  blink::WebMediaDeviceInfoArray Enumerate() const;
  bool HasConsent(const std::string& id) const;
  using Ready = base::OnceCallback<void(
      alloy::capture::MicrophoneBroker::Result,
      alloy::capture::MicrophoneBroker::Endpoint,
      base::ScopedClosureRunner)>;
  void Request(const std::string& id, Ready ready) const;

 private:
  WeakDocumentPtr document_;
  base::WeakPtr<AlloyMicrophoneDocument> admission_;
};

}  // namespace content

#endif  // CONTENT_BROWSER_ALLOY_MICROPHONE_CAPTURE_H_
