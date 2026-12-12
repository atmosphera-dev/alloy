// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PLAYER_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PLAYER_H_
// Test/reference app only, never linked into the guest library or browser.
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include "include/alloy/alloy_guest_media.h"
#include "include/alloy/alloy_guest_stream.h"
#include "brave/alloy/guest/media/reference_picture.h"
#include "brave/alloy/guest/media/reference_wayland.h"
namespace alloy::reference {
struct InteractiveWindow;
class WindowGpuRetirements;
struct PictureCode { bool valid; uint32_t number; bool flash; bool response; uint64_t content_hash; };
PictureCode Inspect(int width, int height, size_t stride,
                     const std::function<size_t(void*, size_t, size_t)>& read);
PictureCode Inspect(CefRefPtr<AlloyGuestFrame> frame);
PictureCode Inspect(const Picture& picture);
std::string PictureCodeFields(const PictureCode& code);
// App-owned presentation and explicit Pulse sink. Native Wayland mode observes
// compositor presentation; the older private harness uses a virtual framebuffer.
// Recording has separate references/queues and an app-owned FFmpeg destination.
class Player {
 public:
  using Report = std::function<void(std::string, std::string)>;
  struct PresentationTiming {
    uint64_t document = 0, generation = 0, epoch = 0, reference = 0;
    uint64_t ready = 0, selected = 0, submitted = 0, latched = 0, presented = 0;
    uint32_t refresh_ns = 0;
    uint64_t uncertainty = 0;
  };
  using Timing = std::function<void(PresentationTiming)>;
  Player();
  ~Player();
  bool Start(std::string root, std::function<uint64_t()> app_clock, Report report,
              bool wayland_window = false, Timing timing = {},
              std::shared_ptr<InteractiveWindow> interactive = {}, WaylandWindow::Resize resize = {},
              bool display_only = false, Report receipt = {});
  void Picture(const alloy::reference::Picture& picture);
  void Audio(CefRefPtr<AlloyGuestAudioPacket> packet);
  void Clock(int64_t offset, uint64_t uncertainty, uint64_t generation);
  void SourceState(const std::string& state);
  void RecorderDelay(unsigned milliseconds);
  bool StallLiveIntakeForTest(unsigned milliseconds);
  bool Finish();
  // The reference consumer calls this after OnClosed and Finish, also when
  // Start failed and destroyed its renderer before the close barrier.
  void OnSessionClosed();
 private:
  class State;
  std::shared_ptr<State> GetState();
  std::unique_ptr<WindowGpuRetirements> failed_gpu_;
  std::mutex state_mutex_;
  std::shared_ptr<State> state_;
  // Clock mappings belong to the session/player, not to a later recording
  // State. Generation zero retires an exchange, never the last valid mapping.
  struct ClockSample {
    int64_t offset = 0;
    uint64_t uncertainty = 0, generation = 0;
  } clock_;
};
}  // namespace alloy::reference
#endif
