// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef UI_OZONE_PUBLIC_ALLOY_APP_CLIPBOARD_H_
#define UI_OZONE_PUBLIC_ALLOY_APP_CLIPBOARD_H_

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "base/component_export.h"
#include "base/functional/callback.h"
#include "base/memory/ref_counted_memory.h"
#include "ui/base/clipboard/clipboard_buffer.h"
#include "ui/ozone/public/platform_clipboard.h"

namespace ui {

// The desktop's clipboard of a platform that has no desktop: the app owns it.
// Without an app, copies stay inside the browser. UI sequence.
class COMPONENT_EXPORT(OZONE_BASE) AlloyAppClipboard final
    : public PlatformClipboard {
 public:
  class App {
   public:
    virtual ~App() = default;
    virtual void OnCopy(ClipboardBuffer buffer, const DataMap& data) = 0;
    virtual std::vector<std::string> GetTypes(ClipboardBuffer buffer) = 0;
    virtual void Read(ClipboardBuffer buffer,
                      const std::string& mime_type,
                      RequestDataClosure callback) = 0;
  };

  AlloyAppClipboard();
  ~AlloyAppClipboard() override;
  static AlloyAppClipboard& Get();

  // Null takes the app away again.
  void SetApp(std::unique_ptr<App> app);
  // Something other than a page was copied. False without an app.
  bool Changed(ClipboardBuffer buffer);

  // PlatformClipboard:
  void OfferClipboardData(ClipboardBuffer buffer, const DataMap& data) override;
  void RequestClipboardData(ClipboardBuffer buffer,
                            const std::string& mime_type,
                            RequestDataClosure callback) override;
  void GetAvailableMimeTypes(ClipboardBuffer buffer,
                             GetMimeTypesClosure callback) override;
  void IsSelectionOwner(ClipboardBuffer buffer,
                        IsSelectionOwnerClosure callback) override;
  void SetClipboardDataChangedCallback(
      ClipboardDataChangedCallback callback) override;
  bool IsSelectionBufferAvailable() const override;

 private:
  bool& copied_by_page(ClipboardBuffer buffer) {
    return copied_by_page_[buffer == ClipboardBuffer::kSelection];
  }

  std::unique_ptr<App> app_;
  // Whose copy is the latest one, per buffer. ClipboardOzone keeps the page's.
  std::array<bool, 2> copied_by_page_ = {};
  ClipboardDataChangedCallback changed_;
};

}  // namespace ui

#endif  // UI_OZONE_PUBLIC_ALLOY_APP_CLIPBOARD_H_
