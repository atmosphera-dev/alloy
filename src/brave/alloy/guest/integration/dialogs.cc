// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/integration/dialogs.h"

#include <utility>
#include "base/functional/bind.h"

namespace alloy::guest::integration {
struct Dialogs::Dialog {
  CefRefPtr<CefJSDialogCallback> callback;  // Empty once the dialog has ended.
  bool otherwise = false;  // What an app without dialogs gets.
  void Close(bool accept, const std::string& answer) {
    if (auto open = std::exchange(callback, nullptr)) open->Continue(accept, answer);
  }
};

Dialogs::Dialogs(Offer offer, std::function<void()> ended)
    : offer_(std::move(offer)), ended_(std::move(ended)) {}
Dialogs::~Dialogs() { Forget(); }

void Dialogs::Open(const char* type, base::DictValue details, bool otherwise,
                   CefRefPtr<CefJSDialogCallback> callback) {
  Forget();
  auto dialog = std::make_shared<Dialog>();
  dialog->callback = callback;
  dialog->otherwise = otherwise;
  current_ = dialog;
  content::AlloyGuestIntegrationData data;
  data.details = std::move(details);
  data.details.Set("type", type);
  data.admitted = base::BindRepeating(
      [](std::shared_ptr<Dialog> dialog) { return !!dialog->callback; }, dialog);
  data.validate_reply = base::BindRepeating(
      [](const base::DictValue& reply, const std::vector<std::string>& bytes) {
        return bytes.empty() && reply.FindBool("accept") && reply.FindString("answer");
      });
  offer_(std::move(data), base::BindOnce([](std::shared_ptr<Dialog> dialog,
      std::optional<content::AlloyGuestIntegrationData> reply) {
    const auto accept = reply ? reply->details.FindBool("accept") : std::nullopt;
    const auto* answer = reply ? reply->details.FindString("answer") : nullptr;
    if (accept && answer) dialog->Close(*accept, *answer);
    else dialog->Close(dialog->otherwise, std::string());
  }, dialog));
}
bool Dialogs::OnJSDialog(CefRefPtr<CefBrowser>, const CefString&, JSDialogType type,
    const CefString& text, const CefString& default_answer,
    CefRefPtr<CefJSDialogCallback> callback, bool&) {
  base::DictValue details;
  details.Set("text", text.ToString());
  details.Set("default-answer", default_answer.ToString());
  Open(type == JSDIALOGTYPE_PROMPT ? "prompt" : type == JSDIALOGTYPE_ALERT ? "alert" : "confirm",
       std::move(details), false, callback);
  return true;
}
bool Dialogs::OnBeforeUnloadDialog(CefRefPtr<CefBrowser>, const CefString&, bool is_reload,
                                   CefRefPtr<CefJSDialogCallback> callback) {
  Open(is_reload ? "reload" : "leave", {}, true, callback);
  return true;
}
void Dialogs::OnResetDialogState(CefRefPtr<CefBrowser>) { Forget(); }
void Dialogs::OnDialogClosed(CefRefPtr<CefBrowser>) { Forget(); }
void Dialogs::Forget() {
  // Somebody else has closed the dialog. Releasing the callback answers "no",
  // which counts only if nobody has answered.
  auto dialog = std::exchange(current_, nullptr);
  if (!dialog || !std::exchange(dialog->callback, nullptr)) return;
  ended_();
}
}  // namespace alloy::guest::integration
