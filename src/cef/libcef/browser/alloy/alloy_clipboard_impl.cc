// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <atomic>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/functional/bind.h"
#include "base/memory/ref_counted_memory.h"
#include "cef/include/alloy/alloy_clipboard.h"
#include "cef/libcef/browser/context.h"
#include "cef/libcef/browser/thread_util.h"
#include "cef/libcef/common/api_version_util.h"
#include "ui/ozone/public/alloy_app_clipboard.h"
#include "ui/ozone/public/ozone_platform.h"

namespace {

using ui::AlloyAppClipboard;
using ui::ClipboardBuffer;
using ui::PlatformClipboard;

class Content final : public AlloyClipboardContent {
 public:
  explicit Content(PlatformClipboard::DataMap data) : data_(std::move(data)) {}
  void GetFormats(std::vector<CefString>& formats) override {
    formats.clear();
    for (const auto& [format, bytes] : data_) {
      formats.emplace_back(format);
    }
  }
  CefRefPtr<CefBinaryValue> GetData(const CefString& format) override {
    auto found = data_.find(format.ToString());
    return found == data_.end() || !found->second || !found->second->size()
               ? nullptr
               : CefBinaryValue::Create(found->second->data(), found->second->size());
  }

 private:
  const PlatformClipboard::DataMap data_;
  IMPLEMENT_REFCOUNTING(Content);
};

class ReadCallback final : public AlloyClipboardReadCallback {
 public:
  explicit ReadCallback(PlatformClipboard::RequestDataClosure callback)
      : callback_(std::move(callback)) {}
  ~ReadCallback() override {
    if (callback_) {
      std::move(callback_).Run(nullptr);
    }
  }
  void Complete(CefRefPtr<CefBinaryValue> data) override {
    // The first call counts, whichever thread it is on.
    if (completed_.exchange(true)) {
      return;
    }
    if (CEF_CURRENTLY_ON_UIT()) {
      Deliver(std::move(data));
    } else {
      CEF_POST_TASK(CEF_UIT, base::BindOnce(&ReadCallback::Deliver, this, std::move(data)));
    }
  }

 private:
  void Deliver(CefRefPtr<CefBinaryValue> data) {
    std::vector<uint8_t> bytes(data ? data->GetSize() : 0);
    if (!bytes.empty()) {
      data->GetData(bytes.data(), bytes.size(), 0);
    }
    std::move(callback_).Run(
        data ? base::MakeRefCounted<base::RefCountedBytes>(std::move(bytes)) : nullptr);
  }

  std::atomic<bool> completed_ = false;
  // UI only.
  PlatformClipboard::RequestDataClosure callback_;
  IMPLEMENT_REFCOUNTING_DELETE_ON_UIT(ReadCallback);
};

class App final : public AlloyAppClipboard::App {
 public:
  explicit App(CefRefPtr<AlloyClipboardHandler> handler)
      : handler_(std::move(handler)) {}
  void OnCopy(ClipboardBuffer buffer, const PlatformClipboard::DataMap& data) override {
    // The app may take itself away in the call.
    auto handler = handler_;
    handler->OnCopy(buffer == ClipboardBuffer::kSelection, new Content(data));
  }
  std::vector<std::string> GetTypes(ClipboardBuffer buffer) override {
    auto handler = handler_;
    std::vector<CefString> formats;
    handler->GetFormats(buffer == ClipboardBuffer::kSelection, formats);
    std::vector<std::string> types;
    for (const auto& format : formats) {
      types.push_back(format.ToString());
    }
    return types;
  }
  void Read(ClipboardBuffer buffer, const std::string& mime_type,
            PlatformClipboard::RequestDataClosure callback) override {
    auto handler = handler_;
    handler->OnRead(buffer == ClipboardBuffer::kSelection, mime_type,
                    new ReadCallback(std::move(callback)));
  }

 private:
  const CefRefPtr<AlloyClipboardHandler> handler_;
};

bool AppOwnsClipboard() {
  return CONTEXT_STATE_VALID() && CEF_CURRENTLY_ON_UIT() &&
         ui::OzonePlatform::IsInitialized() &&
         ui::OzonePlatform::GetInstance()->GetPlatformClipboard() ==
             &AlloyAppClipboard::Get();
}

// The handler must not outlive the browser that calls it.
class Shutdown final : public CefContext::Observer {
 public:
  static void Watch() {
    static bool watching = false;
    if (!std::exchange(watching, true)) {
      CefContext::Get()->AddObserver(new Shutdown);
    }
  }
  void OnContextDestroyed() override {
    AlloyAppClipboard::Get().SetApp(nullptr);
    CefContext::Get()->RemoveObserver(this);
    delete this;
  }
};

}  // namespace

bool AlloySetClipboardHandler(CefRefPtr<AlloyClipboardHandler> handler) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  if (!AppOwnsClipboard()) {
    return false;
  }
  Shutdown::Watch();
  AlloyAppClipboard::Get().SetApp(
      handler ? std::make_unique<App>(std::move(handler)) : nullptr);
  return true;
}

bool AlloyClipboardChanged(bool selection) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  return AppOwnsClipboard() &&
         AlloyAppClipboard::Get().Changed(selection ? ClipboardBuffer::kSelection
                                                    : ClipboardBuffer::kCopyPaste);
}
