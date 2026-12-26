// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_STREAM_INPUT_H_
#define BRAVE_ALLOY_GUEST_STREAM_INPUT_H_
#include <set>
#include <functional>
#include <map>
#include "brave/alloy/guest/providers.h"
#include "brave/alloy/guest/stream/interaction.h"
#include "brave/alloy/guest/session/view_referee.h"
#include "cef/include/alloy/alloy_guest_stream.h"
#include "cef/include/cef_browser.h"
namespace alloy::guest::stream {
CefRefPtr<CefDictionaryValue> ParseDetails(const std::string& json);
std::string WriteDetails(CefRefPtr<CefDictionaryValue> dictionary);
CefRefPtr<AlloyGuestInteraction> MakeInteraction(Owner owner, InteractionData data);
bool ValidUtf16(const CefString& text);
bool MapSurfacePoint(const CefRect& view, bool popup_visible,
    const CefRect& popup, uint64_t surface, double x, double y,
    bool allow_outside, double* root_x, double* root_y);
class Input {
 public:
  using Receipt = std::function<void(Owner, InteractionData)>;
  using SendTouch = std::function<void(const CefTouchEvent&)>;
  using SendKey = std::function<void(const CefKeyEvent&)>;
  explicit Input(std::shared_ptr<ViewReferee> referee) : referee_(std::move(referee)) {}
  void DispatchTouch(Owner owner, uint64_t epoch, const CefTouchEvent& event, SendTouch send);
  void DispatchButton(Owner owner, uint64_t epoch, int button, std::string identity,
                      bool up, std::function<void()> lost);
  void CaptureLost(const std::string& identity, std::function<void()> lost);
  void DispatchKey(Owner owner, uint64_t epoch, const std::string& identity,
                   const CefKeyEvent& event, SendKey send);
  void RetireTarget(const std::string& identity, std::function<void()> lost);
  // An input is admitted when it arrives. Zero means that it has ended already.
  ViewReferee::Ticket Admit(Owner owner, const InteractionData& input, Receipt receipt,
                            const DeliveryCheck& check, const std::function<uint64_t()>& clock,
                            const ProviderReply& provider_reply = {});
  // All other checks are made against the view as it is when the input's turn comes.
  void Dispatch(ViewReferee::Ticket ticket, Owner owner, uint64_t generation, const CefRect& view,
                bool popup_visible, const CefRect& popup,
                CefRefPtr<CefBrowser> browser, bool document_ready, InteractionData input,
                std::function<uint64_t()> clock, DeliveryCheck check = {},
                std::function<SendKey()> bind_key = {});
 private:
  uint64_t last_id_ = 0;
  struct HeldTouch { CefTouchEvent event; ViewReferee::Ticket ticket = 0; };
  const std::shared_ptr<ViewReferee> referee_;
  std::map<int, std::shared_ptr<HeldTouch>> touches_;
  std::map<int, std::string> buttons_;
  ViewReferee::Ticket capture_ = 0;
  std::map<std::pair<std::string, int>, ViewReferee::Ticket> keys_;
  uint64_t next_key_ = 1;
};
}  // namespace alloy::guest::stream
#endif
