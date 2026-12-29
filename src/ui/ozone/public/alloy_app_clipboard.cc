// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "ui/ozone/public/alloy_app_clipboard.h"

#include <utility>

#include "base/no_destructor.h"

namespace ui {

AlloyAppClipboard::AlloyAppClipboard() = default;
AlloyAppClipboard::~AlloyAppClipboard() = default;

// static
AlloyAppClipboard& AlloyAppClipboard::Get() {
  static base::NoDestructor<AlloyAppClipboard> clipboard;
  return *clipboard;
}

void AlloyAppClipboard::SetApp(std::unique_ptr<App> app) {
  app_ = std::move(app);
  for (auto buffer : {ClipboardBuffer::kCopyPaste, ClipboardBuffer::kSelection}) {
    // What pages copied before is on no clipboard any more.
    copied_by_page(buffer) = false;
    if (changed_) {
      changed_.Run(buffer);
    }
  }
}

bool AlloyAppClipboard::Changed(ClipboardBuffer buffer) {
  if (!app_) {
    return false;
  }
  copied_by_page(buffer) = false;
  if (changed_) {
    changed_.Run(buffer);
  }
  return true;
}

void AlloyAppClipboard::OfferClipboardData(ClipboardBuffer buffer,
                                           const DataMap& data) {
  copied_by_page(buffer) = true;
  if (changed_) {
    changed_.Run(buffer);
  }
  if (app_) {
    app_->OnCopy(buffer, data);
  }
}

void AlloyAppClipboard::RequestClipboardData(ClipboardBuffer buffer,
                                             const std::string& mime_type,
                                             RequestDataClosure callback) {
  if (app_) {
    app_->Read(buffer, mime_type, std::move(callback));
  } else {
    std::move(callback).Run(nullptr);
  }
}

void AlloyAppClipboard::GetAvailableMimeTypes(ClipboardBuffer buffer,
                                              GetMimeTypesClosure callback) {
  std::move(callback).Run(app_ ? app_->GetTypes(buffer)
                               : std::vector<std::string>());
}

void AlloyAppClipboard::IsSelectionOwner(ClipboardBuffer buffer,
                                         IsSelectionOwnerClosure callback) {
  std::move(callback).Run(copied_by_page(buffer));
}

void AlloyAppClipboard::SetClipboardDataChangedCallback(
    ClipboardDataChangedCallback callback) {
  changed_ = std::move(callback);
}

bool AlloyAppClipboard::IsSelectionBufferAvailable() const {
  return true;
}

}  // namespace ui
