// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_INTEGRATION_DIALOGS_H_
#define BRAVE_ALLOY_GUEST_INTEGRATION_DIALOGS_H_
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include "cef/include/cef_jsdialog_handler.h"
#include "content/public/browser/alloy_guest_integration.h"
namespace alloy::guest::integration {
// The dialogs of one view's pages, asked of the app. Without an answer they
// close as in a browser that shows none: "no", and leaving a page goes on.
class Dialogs final : public CefJSDialogHandler {
 public:
  using Offer = std::function<void(content::AlloyGuestIntegrationData,
                                   content::AlloyGuestIntegration::Reply)>;
  // |ended| lets the owner of the requests notice that a dialog is gone.
  Dialogs(Offer offer, std::function<void()> ended);
  ~Dialogs() override;
  bool OnJSDialog(CefRefPtr<CefBrowser>, const CefString& origin_url, JSDialogType type,
                  const CefString& message_text, const CefString& default_prompt_text,
                  CefRefPtr<CefJSDialogCallback> callback, bool& suppress_message) override;
  bool OnBeforeUnloadDialog(CefRefPtr<CefBrowser>, const CefString& message_text, bool is_reload,
                            CefRefPtr<CefJSDialogCallback> callback) override;
  void OnResetDialogState(CefRefPtr<CefBrowser>) override;
  void OnDialogClosed(CefRefPtr<CefBrowser>) override;
 private:
  struct Dialog;
  void Open(const char* type, base::DictValue details, bool otherwise,
            CefRefPtr<CefJSDialogCallback> callback);
  void Forget();
  const Offer offer_;
  const std::function<void()> ended_;
  std::shared_ptr<Dialog> current_;
  IMPLEMENT_REFCOUNTING(Dialogs);
};
}  // namespace alloy::guest::integration
#endif
