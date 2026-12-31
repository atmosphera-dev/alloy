// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/stream/view.h"
#include "brave/alloy/guest/media/reference_time_bridge.h"
#include "brave/alloy/guest/stream/native_frame_clock.h"
#include "brave/alloy/guest/stream/native_key_dispatch.h"
#include "cef/libcef/browser/alloy/alloy_browser_host_impl.h"

#include <cmath>
#include <limits>
#include <utility>
#include "base/check.h"
#include "base/strings/string_number_conversions.h"
#include "ui/gfx/geometry/size.h"
#include "ui/gfx/geometry/point.h"

namespace alloy::guest::stream {
bool View::Point(uint64_t document, uint64_t generation, uint64_t surface,
                     int x, int y, bool outside, CefMouseEvent* result) const {
  if (!result || !started() || document != owner_.document || generation != generation_) return false;
  double root_x = 0, root_y = 0;
  if (!MapSurfacePoint(rect(), popup_visible_, popup_, surface, x, y, outside,
                           &root_x, &root_y)) return false;
  result->x = root_x; result->y = root_y;
  return true;
}
namespace {
// Match the exact float scaling used by pinned CEF's SizeInPixels and
// GetCompositorViewportPixelSize, not a double approximation of that geometry.
bool Pixels(int width, int height, double scale, gfx::Size* result) {
  const float native = static_cast<float>(scale);
  const float physical_width = static_cast<float>(width) * native;
  const float physical_height = static_cast<float>(height) * native;
  if (width <= 0 || height <= 0 || !std::isfinite(native) || native <= 0 ||
      !std::isfinite(physical_width) || !std::isfinite(physical_height) ||
      std::ceil(static_cast<double>(physical_width)) > std::numeric_limits<int>::max() ||
      std::ceil(static_cast<double>(physical_height)) > std::numeric_limits<int>::max()) return false;
  *result = gfx::ScaleToCeiledSize(gfx::Size(width, height), native);
  return !result->IsEmpty();
}
}
View::View(Owner owner, int width, int height, StreamEvent event,
           SendResource resource, std::function<uint64_t()> clock,
           std::function<std::optional<uint64_t>(base::TimeTicks)> reference_clock,
            std::string gpu_adapter, bool gpu_frames,
            std::function<void()> gpu_pictures_lost,
            std::function<void(bool)> picture_progress,
            std::shared_ptr<ViewReferee> referee, InOrder in_order)
     : owner_(owner), width_(width), height_(height),
        referee_(referee ? std::move(referee) : std::make_shared<ViewReferee>(owner.view)),
        pictures_(referee_), gpu_adapter_(std::move(gpu_adapter)), gpu_frames_(gpu_frames),
        input_(referee_), event_(std::move(event)),
       resource_(std::move(resource)), clock_(std::move(clock)),
       reference_clock_(std::move(reference_clock)),
       gpu_pictures_lost_(std::move(gpu_pictures_lost)),
       picture_progress_(std::move(picture_progress)), in_order_(std::move(in_order)) {}
void View::Bind(CefRefPtr<CefBrowser> browser) { browser_ = browser; }
bool View::PixelSize(CefSize& size) const {
  gfx::Size pixels;
  if (!Pixels(width_, height_, scale_, &pixels)) return false;
  size = CefSize(pixels.width(), pixels.height());
  return true;
}
bool View::InitialGeometry(int width, int height, double scale) {
  size_t stride = 0, bytes = 0;
  scale = static_cast<float>(scale);
  gfx::Size physical;
  if (started_ || retired_ || !Pixels(width, height, scale, &physical) ||
      !FrameBytes(physical.width(), physical.height(), &stride, &bytes)) return false;
  width_ = width; height_ = height; scale_ = scale;
  return true;
}
void View::SetOwner(Owner owner) {
  if (retired_ || owner == owner_) return;
  const bool replace_copier = gpu_frames_ && !gpu_capture_failed_ && started_ &&
      owner.generation != owner_.generation;
  if (owner.document != owner_.document) {
    popup_visible_ = false; popup_ = CefRect();
    adverts_hidden_since_ = {};
  }
  owner_ = owner;
  if (replace_copier) {
    if (auto copier = media::CreateNativeGpuCopier(gpu_adapter_))
      pictures_.UseGpu(std::move(copier));
    else
      GpuCaptureFailed();
  }
  if (!AdvanceInputGeneration()) return;
  Configured();
  PopupState();
}
bool View::AdvanceInputGeneration() {
  if (generation_ == std::numeric_limits<uint64_t>::max()) {
    Retire();
    return false;
  }
  ResetFrameClock();
  ++generation_;
  // Retire original native input before publishing replacement geometry.
  // Held touch cancellation and capture loss clear state before CEF reentry.
  referee_->Advance(owner_, generation_);
  return !retired_;
}
void View::Retire() {
  ResetFrameClock();
  retired_ = true;
  referee_->BeginClose();
  pictures_.Retire();
  browser_ = nullptr;
}
void View::ResetFrameClock() {
  if (!frame_clock_) return;
  if (browser_) {
    auto host = AlloyBrowserHostImpl::FromBaseChecked(CefBrowserHostBase::FromBrowser(browser_));
    if (host) host->SetAlloyGuestFrameClock(nullptr);
  }
  frame_clock_->Detach(); frame_clock_.reset();
}
bool View::Screen(CefScreenInfo& screen) const {
  screen.device_scale_factor = scale_;
  screen.depth = 32;
  screen.depth_per_component = 8;
  screen.rect = rect();
  screen.available_rect = rect();
  return true;
}
bool View::ScreenPoint(int x, int y, int& screen_x, int& screen_y) const {
  const double sx = std::round(x * scale_), sy = std::round(y * scale_);
  if (sx < std::numeric_limits<int>::min() || sx > std::numeric_limits<int>::max() ||
      sy < std::numeric_limits<int>::min() || sy > std::numeric_limits<int>::max())
    return false;
  const auto point = gfx::ScaleToRoundedPoint(gfx::Point(x, y), static_cast<float>(scale_));
  screen_x = point.x(); screen_y = point.y();
  return true;
}
void View::Configured() {
  if (!started_ || retired_) return;
  if (cpu_epoch_ && !gpu_frames_) referee_->ArmCpu(owner_, generation_, cpu_epoch_);
  std::string payload;
  std::vector<std::string> fields{std::to_string(generation_), std::to_string(width_),
      std::to_string(height_), base::NumberToString(scale_)};
  if (cpu_epoch_ && !gpu_frames_) {
    fields.push_back(kObserveCpuOperation);
    fields.push_back(std::to_string(cpu_epoch_));
  }
  PackFields(fields, &payload);
  referee_->Boundary([event = event_, owner = owner_, payload = std::move(payload)]() mutable {
    event(owner, "configured", std::move(payload));
  });
  // Pictures belong to one generation, the one of an open list as well.
  if (browser_) browser_->GetHost()->Invalidate(PET_VIEW);
  if (browser_ && popup_visible_) browser_->GetHost()->Invalidate(PET_POPUP);
}
bool View::UseCpuPictures() {
  if (retired_ || !std::exchange(gpu_frames_, false)) return false;
  gpu_capture_failed_ = false;
  pictures_.UseCpu();
  if (AdvanceInputGeneration()) { Configured(); PopupState(); }
  return !retired_;
}
void View::ArmCpu(uint64_t epoch) {
  if (retired_ || epoch <= cpu_epoch_) return;
  cpu_epoch_ = epoch;
  if (gpu_frames_ || !started_) return;
  referee_->ArmCpu(owner_, generation_, epoch);
  std::string payload;
  PackFields({std::to_string(generation_), std::to_string(epoch)}, &payload);
  referee_->Boundary([event = event_, owner = owner_, payload = std::move(payload)]() mutable {
    event(owner, kObserveCpuOperation, std::move(payload));
  });
  if (browser_) browser_->GetHost()->Invalidate(PET_VIEW);
}
bool View::HasCpu(uint64_t epoch) const {
  return referee_->HasCpu(owner_, generation_, epoch);
}
bool View::TryGpuPictures() {
  if (retired_ || gpu_frames_) return false;
  if (started_) {
    // Do not stop CPU production until the new copier has opened the same
    // admitted node. The pool keeps every old lease through both switches.
    auto copier = media::CreateNativeGpuCopier(gpu_adapter_);
    if (!copier) return false;
    pictures_.UseGpu(std::move(copier));
  }
  gpu_frames_ = true;
  cpu_epoch_ = 0;
  if (AdvanceInputGeneration()) { Configured(); PopupState(); }
  return !retired_;
}
void View::GpuCaptureFailed() {
  if (retired_ || !gpu_frames_ || std::exchange(gpu_capture_failed_, true)) return;
  if (gpu_pictures_lost_) gpu_pictures_lost_();
}
void View::AdvertsAreHidden() {
  adverts_hidden_since_ = base::TimeTicks::Now();
  if (!started()) return;
  // Pictures with it may have come already. The page may never change again.
  if (browser_) browser_->GetHost()->Invalidate(PET_VIEW);
  if (browser_ && popup_visible_) browser_->GetHost()->Invalidate(PET_POPUP);
}
bool View::TakenAfterHiding() const {
  const auto* source = media::ScopedSourceReference::Frame();
  return source && !adverts_hidden_since_.is_null() && source->captured >= adverts_hidden_since_;
}
void View::Paint(uint64_t surface, const void* pixels, int width, int height) {
  if (retired_ || !started_ || gpu_frames_) return;
  gfx::Size physical;
  const auto dimensions = surface ? popup_ : rect();
  if ((surface && !popup_visible_) || !Pixels(dimensions.width, dimensions.height, scale_, &physical)) return;
  // CEF may deliver an old-size paint while a resize is in flight. It must not
  // acquire the replacement geometry's identity.
  if (width != physical.width() || height != physical.height()) return;
  const auto* source = media::ScopedSourceReference::Frame();
  auto reference = source && reference_clock_ ? reference_clock_(source->reference) : std::nullopt;
  auto info = pictures_.CaptureCpu(owner_, generation_, surface, width, height, pixels, clock_(),
                                   reference, source ? source->source_us : 0);
  if (!info) { starved_[surface] = true; return; }
  info->adverts_hidden = TakenAfterHiding();
  const uint64_t cpu_epoch = cpu_epoch_;
  const bool advancing = IsAdvancingCpuPicture(*info);
  std::string description, packet;
  PackFrame(*info, &description);
  PackExtension({Feature::kStream, info->token, "frame", description}, &packet);
  if (!resource_({Message::kExtensionResource, {}, 0, owner_, std::move(packet)},
                   {pictures_.CpuHandle(info->token)})) {
    pictures_.Drop(info->owner, info->token);
    starved_[surface] = true;
    return;
  }
  // A control announcement is the ordering barrier. A resource arriving first
  // cannot be presented until control admits this exact original owner/token.
  if (!pictures_.Publish(info->owner, info->token, [&] {
        if (cpu_epoch && advancing)
          referee_->CpuPicture(info->owner, info->generation, cpu_epoch, info->token);
        event_(info->owner, "frame", std::move(description));
      })) {
    pictures_.Drop(info->owner, info->token); return;
  }
  // An idle view can lack compositor damage after the rebind frame.
  if (!advancing && !surface && cpu_epoch_ && !HasCpu(cpu_epoch_) && browser_)
    browser_->GetHost()->Invalidate(PET_VIEW);
}
void View::AcceleratedPaint(uint64_t surface, const CefAcceleratedPaintInfo& native) {
  if (!started() || !gpu_frames_ || gpu_capture_failed_) return;
  const auto dimensions = surface ? popup_ : rect();
  gfx::Size physical;
  if ((surface && !popup_visible_) || !Pixels(dimensions.width, dimensions.height, scale_, &physical) ||
      native.extra.visible_rect.width != physical.width() || native.extra.visible_rect.height != physical.height()) return;
  media::GpuSource source;
  source.width = physical.width(); source.height = physical.height(); source.modifier = native.modifier;
  source.coded_width = native.extra.coded_size.width; source.coded_height = native.extra.coded_size.height;
  source.x = native.extra.visible_rect.x; source.y = native.extra.visible_rect.y;
  if (native.format == CEF_COLOR_TYPE_BGRA_8888) source.format = media::kGpuArgb8888;
  else if (native.format == CEF_COLOR_TYPE_RGBA_8888) source.format = media::kGpuAbgr8888;
  if (native.plane_count > 0 && native.plane_count <= 4) {
    for (int i = 0; i < native.plane_count; ++i) {
      source.handles.push_back(native.planes[i].fd);
      source.planes.push_back({native.planes[i].stride, native.planes[i].offset, 0});
    }
  }
  const auto* timing = media::ScopedSourceReference::Frame();
  auto reference = timing && reference_clock_ ? reference_clock_(timing->reference) : std::nullopt;
  bool unavailable = false;
  auto info = pictures_.CaptureGpu(owner_, generation_, surface, source, clock_(), reference,
                                   timing ? timing->source_us : 0, &unavailable);
  if (unavailable) { GpuCaptureFailed(); return; }
  if (!info) { starved_[surface] = true; return; }
  info->adverts_hidden = TakenAfterHiding();
  std::string description, packet;
  if (!PackFrame(*info, &description) || !PackExtension({Feature::kStream, info->token, "frame", description}, &packet) ||
      !resource_({Message::kExtensionResource, {}, 0, owner_, std::move(packet)}, pictures_.GpuHandles(info->token))) {
    pictures_.Drop(info->owner, info->token); starved_[surface] = true; return;
  }
  if (!pictures_.Publish(owner_, info->token, [&] { event_(owner_, "frame", std::move(description)); })) {
    pictures_.Drop(info->owner, info->token); return;
  }
  if (picture_progress_) picture_progress_(true);
}
void View::PopupState() {
  if (!started_ || retired_) return;
  std::string payload;
  PackFields({std::to_string(generation_), popup_visible_ ? "1" : "0", std::to_string(popup_.x),
               std::to_string(popup_.y), std::to_string(popup_.width), std::to_string(popup_.height), "DIP"}, &payload);
  event_(owner_, "popup", std::move(payload));
}
void View::PopupShow(bool visible) {
  if (retired_ || popup_visible_ == visible) return;
  popup_visible_ = visible;
  if (AdvanceInputGeneration()) { Configured(); PopupState(); }
}
void View::PopupSize(const CefRect& rectangle) {
  if (retired_ || rectangle.width <= 0 || rectangle.height <= 0) return;
  popup_ = rectangle;
  if (AdvanceInputGeneration()) { Configured(); PopupState(); }
}
void View::Cursor(cef_cursor_type_t type, const CefCursorInfo& info) {
  if (!started_ || retired_ || type < 0 || type >= CT_NUM_VALUES) return;
  size_t stride = 0, bytes = 0;
  std::string pixels;
  const bool custom = type == CT_CUSTOM;
  if (custom) {
    if (!info.buffer || !FrameBytes(info.size.width, info.size.height, &stride, &bytes) ||
        bytes > kMaxControlPayload || !std::isfinite(info.image_scale_factor) || info.image_scale_factor <= 0 ||
        info.hotspot.x < 0 || info.hotspot.y < 0 || info.hotspot.x >= info.size.width || info.hotspot.y >= info.size.height) {
      event_(owner_, "unavailable", {}); return;
    }
    pixels.assign(static_cast<const char*>(info.buffer), bytes);
  }
  std::string payload;
  if (!PackFields({std::to_string(generation_), std::to_string(type),
      std::to_string(custom ? info.size.width : 0), std::to_string(custom ? info.size.height : 0),
      std::to_string(custom ? info.hotspot.x : 0), std::to_string(custom ? info.hotspot.y : 0),
      base::NumberToString(custom ? info.image_scale_factor : 1.0f), std::move(pixels)}, &payload)) {
    event_(owner_, "unavailable", {}); return;
  }
  event_(owner_, "cursor", std::move(payload));
}
void View::Ime(const CefRange& selection, const std::vector<CefRect>& bounds) {
  if (!started_ || retired_) return;
  auto data = CefDictionaryValue::Create();
  auto range = CefListValue::Create();
  range->SetInt(0, selection.from); range->SetInt(1, selection.to); data->SetList("selection", range);
  auto rectangles = CefListValue::Create();
  for (size_t i = 0; i < bounds.size(); ++i) {
    auto rectangle = CefListValue::Create();
    rectangle->SetInt(0, bounds[i].x); rectangle->SetInt(1, bounds[i].y);
    rectangle->SetInt(2, bounds[i].width); rectangle->SetInt(3, bounds[i].height);
    rectangles->SetList(i, rectangle);
  }
  data->SetList("bounds", rectangles);
  std::string payload;
  if (PackFields({std::to_string(generation_), WriteDetails(data)}, &payload))
    event_(owner_, "ime-bounds", std::move(payload));
  else event_(owner_, "unavailable", {});
}
void View::Call(const Owner& owner, const std::string& operation,
                const std::string& payload, bool document_ready, ProviderReply reply,
                DeliveryCheck check) {
  if (retired_ || owner != owner_ || !browser_) {
    reply(operation == "input" || operation == "presentation-timing" ?
              ProviderResult::kRetired : ProviderResult::kCancelled, {});
    return;
  }
  std::vector<std::string> fields;
  uint64_t values[5] = {};
  if (operation == "input") {
    InteractionData input;
    if (!started_ || !UnpackInteraction(payload, &input) || !FitsInteraction(input)) {
      reply(ProviderResult::kFailed, {}); return;
    }
    auto receipt = [event = event_, reply](Owner original, InteractionData value) {
      std::string packed;
      if (PackInteraction(value, &packed)) event(original, kInteractionOperation, std::move(packed));
      reply(ProviderResult::kOk, {});
    };
    const auto ticket = input_.Admit(owner, input, std::move(receipt), check, clock_, reply);
    if (!ticket) return;
    const auto kind = input.kind;
    auto send = [this, ticket, owner, document_ready, input = std::move(input), check = std::move(check)]() mutable {
      // Capture the native key target only if Input commits a shared key effect.
      auto bind_key = [browser = browser_] { return BindNativeKey(browser); };
      input_.Dispatch(ticket, owner, generation_, rect(), popup_visible_, popup_, browser_, document_ready,
                      std::move(input), clock_, std::move(check), std::move(bind_key));
    };
    if (in_order_) in_order_(kind, std::move(send)); else send();
    return;
  } else if (operation == "presentation-timing") {
    uint64_t timing[10] = {};
    if (!started_ || !document_ready || !UnpackFields(payload, 10, &fields)) {
      reply(ProviderResult::kFailed, {}); return;
    }
    for (unsigned i = 0; i < 10; ++i)
      if (!ParseUnsigned(fields[i], &timing[i])) { reply(ProviderResult::kFailed, {}); return; }
    PresentationTiming sample{timing[1], timing[2], timing[3], timing[4], timing[5],
                              timing[6], timing[7], timing[8], timing[9]};
    if (timing[0] != generation_) { reply(ProviderResult::kRetired, {}); return; }
    if (!sample.Valid(clock_())) {
      reply(ProviderResult::kFailed, {}); return;
    }
    if (check && !check()) { reply(ProviderResult::kRetired, {}); return; }
    if (!frame_clock_) frame_clock_ = std::make_shared<NativeFrameClock>(fps_, frame_slots_, reference_clock_,
        [event = event_, owner = owner_, generation = generation_](
            uint64_t epoch, bool phased, uint64_t begin, uint64_t interval, uint64_t budget) {
      std::string body;
      if (PackFields({std::to_string(generation), std::to_string(epoch), phased ? "1" : "0",
          std::to_string(begin), std::to_string(interval), std::to_string(budget)}, &body))
        event(owner, "native-frame-clock", std::move(body));
    }, referee_, owner_, generation_);
    if (!sample.clear() && !frame_clock_->attached()) {
      auto host = AlloyBrowserHostImpl::FromBaseChecked(CefBrowserHostBase::FromBrowser(browser_));
      if (!host || !host->SetAlloyGuestFrameClock(frame_clock_)) {
        frame_clock_.reset(); reply(ProviderResult::kUnavailable, {}); return;
      }
    }
    if (!frame_clock_->Update(sample)) { reply(ProviderResult::kFailed, {}); return; }
  } else if (operation == "picture-observed") {
    uint64_t generation = 0, epoch = 0, token = 0;
    if (!UnpackFields(payload, 3, &fields) ||
        !ParseUnsigned(fields[0], &generation) || !ParseUnsigned(fields[1], &epoch) ||
        !ParseUnsigned(fields[2], &token) || generation != generation_ ||
        gpu_frames_ || epoch != cpu_epoch_ || !referee_->ObserveCpu(owner, generation, epoch, token)) {
      reply(ProviderResult::kRetired, {}); return;
    }
  } else if (operation == "start") {
    size_t stride = 0, bytes = 0;
    gfx::Size physical;
    if (started_ || !UnpackFields(payload, 2, &fields) ||
        !ParseUnsigned(fields[0], &values[0]) ||
        values[0] > std::numeric_limits<uint32_t>::max() ||
        !ParseUnsigned(fields[1], &values[1]) ||
        !Pixels(width_, height_, scale_, &physical) ||
        !FrameBytes(physical.width(), physical.height(), &stride, &bytes) ||
        bytes > values[1]) {
      reply(ProviderResult::kFailed, {});
      return;
    }
    if (!pictures_.Configure(values[0], values[1])) { reply(ProviderResult::kFailed, {}); return; }
    bool lost = false;
    if (gpu_frames_) {
      auto copier = media::CreateNativeGpuCopier(gpu_adapter_);
      lost = !copier;
      if (copier) pictures_.UseGpu(std::move(copier));
    }
    started_ = true;
    frame_slots_ = values[0];
    byte_budget_ = values[1];
    if (lost) GpuCaptureFailed();
    else Configured();
  } else if (operation == "configure") {
    double scale = 0;
    int width = 0, height = 0;
    gfx::Size physical;
    size_t stride = 0, bytes = 0;
    if (!started_ || !UnpackFields(payload, 4, &fields) ||
        !base::StringToInt(fields[0], &width) || !base::StringToInt(fields[1], &height) ||
        !base::StringToDouble(fields[2], &scale) ||
        !std::isfinite(static_cast<float>(scale)) || static_cast<float>(scale) <= 0 ||
        !ParseUnsigned(fields[3], &values[3]) || values[3] < 1 || values[3] > 60 ||
        !Pixels(width, height, scale, &physical) ||
        !FrameBytes(physical.width(), physical.height(), &stride, &bytes) ||
        bytes > byte_budget_ ||
        generation_ == std::numeric_limits<uint64_t>::max()) {
      reply(ProviderResult::kFailed, {});
      return;
    }
    width_ = width; height_ = height; scale_ = static_cast<float>(scale); fps_ = values[3];
    if (!AdvanceInputGeneration()) {
      reply(ProviderResult::kCancelled, {}); return;
    }
    browser_->GetHost()->SetWindowlessFrameRate(fps_);
    browser_->GetHost()->NotifyScreenInfoChanged();
    browser_->GetHost()->WasResized();
    Configured();
  } else {
    reply(ProviderResult::kUnavailable, {});
    return;
  }
  reply(ProviderResult::kOk, {});
}
void View::Release(const Owner& original, const std::string& payload, ProviderReply reply) {
  uint64_t token = 0;
  bool released = false;
  if (payload.starts_with("failed:")) {
    bool current_copier = false;
    released = original.view == owner_.view && ParseUnsigned(payload.substr(7), &token) &&
        pictures_.FailGpuLease(original, token, &current_copier);
    if (current_copier) GpuCaptureFailed();
  } else {
    const auto release_token = payload.starts_with("retired:") ? payload.substr(8) : payload;
    released = ParseUnsigned(release_token, &token) && original.view == owner_.view &&
        pictures_.Release(original, token);
  }
  if (released && !retired_ && browser_) {
    if (std::exchange(starved_[0], false)) browser_->GetHost()->Invalidate(PET_VIEW);
    if (std::exchange(starved_[1], false) && popup_visible_) browser_->GetHost()->Invalidate(PET_POPUP);
  }
  reply(released ? ProviderResult::kOk : ProviderResult::kFailed, {});
}
}  // namespace alloy::guest::stream
