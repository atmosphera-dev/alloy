// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_MEDIA_HOST_H_
#define BRAVE_ALLOY_GUEST_MEDIA_MEDIA_HOST_H_
#include <memory>
#include "brave/alloy/guest/media/session_clock.h"
#include "brave/alloy/guest/stream/view.h"
#include "cef/include/cef_audio_handler.h"
namespace alloy::guest::media {
// Native-view child: browser lifecycle/transport are injected, never imported.
class Host {
 public:
  Host(Owner owner, std::shared_ptr<const SessionClock> clock,
       stream::StreamEvent event, stream::SendResource resource,
       std::function<void(bool)> capture_ready);
  ~Host();
  void OwnerChanged(Owner owner, bool ready);
  void Retire();
  bool Parameters(CefAudioParameters& params);
  void Started(const CefAudioParameters& params, int channels);
  void Packet(const float** channels, int frames);
  void Stopped();
  void Error();
  void Call(Owner owner, const std::string& operation, const std::string& payload,
             ProviderReply reply);
  void Release(Owner owner, const std::string& payload, ProviderReply reply);
 private:
  class State;
  const std::shared_ptr<State> state_;
};
}  // namespace alloy::guest::media
#endif
