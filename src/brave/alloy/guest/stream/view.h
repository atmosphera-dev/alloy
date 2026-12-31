// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_STREAM_VIEW_H_
#define BRAVE_ALLOY_GUEST_STREAM_VIEW_H_

#include <array>
#include <functional>
#include "base/time/time.h"
#include "brave/alloy/guest/session/action_order.h"
#include "brave/alloy/guest/session/extensions.h"
#include "brave/alloy/guest/stream/input.h"
#include "brave/alloy/guest/stream/picture_pools.h"
#include "cef/include/cef_browser.h"

namespace alloy::guest::stream {
class NativeFrameClock;
using StreamEvent = std::function<void(Owner, std::string, std::string)>;
using SendResource = std::function<bool(Envelope, const std::vector<int>&)>;
class View {
 public:
  View(Owner owner, int width, int height, StreamEvent event,
        SendResource resource, std::function<uint64_t()> clock,
        std::function<std::optional<uint64_t>(base::TimeTicks)> reference_clock = {},
         std::string gpu_adapter = {}, bool gpu_frames = false,
         std::function<void()> gpu_pictures_lost = {},
         std::function<void(bool)> picture_progress = {},
         std::shared_ptr<ViewReferee> referee = {}, InOrder in_order = {});
  void Bind(CefRefPtr<CefBrowser> browser);
  bool InitialGeometry(int width, int height, double scale);
  bool started() const { return started_ && !retired_; }
  uint64_t generation() const { return generation_; }
  double scale() const { return scale_; }
  bool PixelSize(CefSize& size) const;
  void SetOwner(Owner owner);
  void Retire();
  CefRect rect() const { return CefRect(0, 0, width_, height_); }
  bool Point(uint64_t document, uint64_t generation, uint64_t surface,
                int x, int y, bool outside, CefMouseEvent* result) const;
  bool Screen(CefScreenInfo& screen) const;
  bool ScreenPoint(int x, int y, int& screen_x, int& screen_y) const;
  void Paint(uint64_t surface, const void* pixels, int width, int height);
  void AcceleratedPaint(uint64_t surface, const CefAcceleratedPaintInfo& info);
  bool uses_gpu_pictures() const { return gpu_frames_; }
  bool UseCpuPictures();
  void ArmCpu(uint64_t epoch);
  bool HasCpu(uint64_t epoch) const;
  bool TryGpuPictures();
  void GpuCaptureFailed();
  // The document has drawn itself after its first round of hiding. Pictures that
  // are taken from now on say so, and one comes in any case.
  void AdvertsAreHidden();
  void PopupShow(bool visible);
  void PopupSize(const CefRect& rectangle);
  void Cursor(cef_cursor_type_t type, const CefCursorInfo& info);
  void Ime(const CefRange& selection, const std::vector<CefRect>& bounds);
  void Call(const Owner& owner, const std::string& operation,
            const std::string& payload, bool document_ready, ProviderReply reply,
            DeliveryCheck check = {});
  void Release(const Owner& original, const std::string& payload, ProviderReply reply);
 private:
  bool TakenAfterHiding() const;
  void Configured();
  void ResetFrameClock();
  bool AdvanceInputGeneration();
  void PopupState();
  Owner owner_;
  int width_;
  int height_;
  double scale_ = 1;
  int fps_ = 30;
  uint64_t generation_ = 1;
  uint64_t byte_budget_ = 0;
  uint32_t frame_slots_ = 0;
  std::shared_ptr<NativeFrameClock> frame_clock_;
  bool started_ = false;
  bool retired_ = false;
  std::array<bool, 2> starved_ = {};
  const std::shared_ptr<ViewReferee> referee_;
  PicturePools pictures_;
  const std::string gpu_adapter_;
  bool gpu_frames_;
  bool gpu_capture_failed_ = false;
  uint64_t cpu_epoch_ = 0;
  base::TimeTicks adverts_hidden_since_;  // Null while it is not known.
  Input input_;
  bool popup_visible_ = false;
  CefRect popup_;
  CefRefPtr<CefBrowser> browser_;
  const StreamEvent event_;
  const SendResource resource_;
  const std::function<uint64_t()> clock_;
  const std::function<std::optional<uint64_t>(base::TimeTicks)> reference_clock_;
  const std::function<void()> gpu_pictures_lost_;
  const std::function<void(bool)> picture_progress_;
  const InOrder in_order_;
};
}  // namespace alloy::guest::stream
#endif
