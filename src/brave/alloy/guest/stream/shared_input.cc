// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "cef/include/alloy/alloy_input.h"

#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon.h>
#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <climits>
#include <cmath>
#include <limits>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "base/functional/bind.h"
#include "brave/alloy/guest/stream/click_sequence.h"
#include "brave/alloy/guest/stream/native_key_dispatch.h"
#include "brave/alloy/guest/stream/stream_client.h"
#include "cef/libcef/browser/thread_util.h"
#include "content/public/browser/web_contents_user_data.h"

namespace {

using alloy::guest::Owner;
using alloy::guest::ViewReferee;
using alloy::guest::stream::BindNativeKey;
using alloy::guest::stream::Input;

struct Axis {
  double delta = 0;
  bool has120 = false;
  int value120 = 0;
  bool stop = false;
};

class Raw final : public AlloyRawInput {
 public:
  enum Kind { kKeymap, kModifiers, kKey, kMotion, kButton, kAxis,
              kFocus, kCaptureLost, kRepeat, kTick };
  explicit Raw(Kind kind, CefString source = {}, uint64_t time = 0)
      : kind(kind), source(std::move(source)), time(time) {}
  Kind kind;
  CefString source;
  uint64_t time;
  std::string bytes;
  std::array<uint32_t, 4> masks{};
  std::array<Axis, 2> axes;
  uint32_t code = 0;
  int action = 0;
  int rate = 0, delay = 0;
  bool down = false;
  double x = 0, y = 0;
 private:
  IMPLEMENT_REFCOUNTING(Raw);
};

enum class Command { kMove, kLeave, kDown, kUp, kWheel, kKey, kFocus, kCaptureLost };
struct Native {
  CefMouseEvent mouse;
  CefKeyEvent key;
  cef_mouse_button_type_t button = MBT_LEFT;
  int clicks = 1;
  int dx = 0, dy = 0;
  bool focus = false;
  bool captured = false;
};

struct RegularInput {
  explicit RegularInput(uint64_t view) : owner{.view = view},
      referee(std::make_shared<ViewReferee>(view)), input(referee) {}
  const Owner owner;
  const std::shared_ptr<ViewReferee> referee;
  Input input;
};

// One native input owner for the CEF view, independent of the app's target
// objects. Close it at the same CEF UI boundary used by other view observers.
class RegularInputOwner final : public content::WebContentsUserData<RegularInputOwner>,
                                public CefBrowserHostBase::Observer {
 public:
  static std::shared_ptr<RegularInput> Get(CefRefPtr<CefBrowser> browser) {
    auto host = CefBrowserHostBase::FromBrowser(browser);
    auto* contents = host->GetWebContents();
    if (!contents) return {};
    CreateForWebContents(contents, host.get());
    return FromWebContents(contents)->input_;
  }
  ~RegularInputOwner() override {
    if (host_) Close(host_);
  }
  void OnBrowserDestroyed(CefBrowserHostBase* host) override { Close(host); }

 private:
  friend class content::WebContentsUserData<RegularInputOwner>;
  RegularInputOwner(content::WebContents* contents, CefBrowserHostBase* host)
      : WebContentsUserData(*contents), host_(host), input_(std::make_shared<RegularInput>(
            static_cast<uint64_t>(host->GetIdentifier()))) {
    host->AddObserver(this);
  }
  void Close(CefBrowserHostBase* host) {
    host_ = nullptr;
    host->RemoveObserver(this);
    auto input = std::move(input_);
    input->referee->BeginClose();
  }
  raw_ptr<CefBrowserHostBase> host_;
  std::shared_ptr<RegularInput> input_;
  WEB_CONTENTS_USER_DATA_KEY_DECL();
};
WEB_CONTENTS_USER_DATA_KEY_IMPL(RegularInputOwner);

class Target final : public AlloyInputTarget {
 public:
  Target(CefRefPtr<CefBrowserHost> host, const CefRect& surface,
         const std::shared_ptr<RegularInput>& input, Input::SendKey key)
      : host_(std::move(host)), surface_(surface), regular_(input), regular_key_(std::move(key)) {}
  Target(CefRefPtr<AlloyGuestStream> stream, uint64_t view, uint64_t doc, uint64_t gen,
         uint64_t surface, base::ScopedFD read_end, base::ScopedFD write_end)
      : stream_(std::move(stream)), view_(view), document_(doc), generation_(gen), guest_surface_(surface),
         revocation_read_(std::make_shared<const base::ScopedFD>(std::move(read_end))),
        revocation_write_(std::move(write_end)) {}

  void Retire() override {
    if (host_ && !CEF_CURRENTLY_ON_UIT()) return;
    if (retired_.exchange(true)) return;
    revocation_write_.reset();
    if (auto regular = regular_.lock()) {
      regular->input.RetireTarget(identity_, [host = host_] { host->SendCaptureLostEvent(); });
    }
    if (stream_ && alloy::guest::stream::IsInputEpochCurrent(stream_, view_, document_, generation_)) {
      auto details = CefDictionaryValue::Create();
      details->SetString("target-identity", identity_);
      details->SetBool("retire-target", true);
      alloy::guest::stream::SendTargetInput(stream_, "input-target-retired", document_, generation_,
          0, 0, "capture-lost", std::move(details));
    }
  }
  bool retired() const {
    return retired_.load() || (stream_ && !alloy::guest::stream::IsInputEpochCurrent(
        stream_, view_, document_, generation_));
  }
  uint64_t identity() const { return id_; }

  bool Submit(Command command, const Native& value, const Raw& raw, uint64_t* id) {
    *id = 0;
    if (retired()) return false;
    if (host_) {
      return CEF_POST_TASK(CEF_UIT, base::BindOnce(&Target::OnUI,
          CefRefPtr<Target>(this), command, value));
    }
    const auto& m = value.mouse;
    auto details = CefDictionaryValue::Create();
    details->SetString("target-identity", identity_);
    const char* kind = nullptr;
    uint64_t surface = 0;
    switch (command) {
      case Command::kMove: case Command::kLeave: case Command::kDown: case Command::kUp:
        kind = "pointer";
        surface = guest_surface_;
        details->SetInt("x", m.x); details->SetInt("y", m.y);
        details->SetString("action", command == Command::kMove ? "move" : command == Command::kLeave ? "leave" :
            command == Command::kDown ? "down" : "up");
        details->SetInt("button", value.button); details->SetInt("clicks", value.clicks);
        details->SetDouble("modifiers", m.modifiers);
        break;
      case Command::kWheel:
        kind = "wheel";
        surface = guest_surface_;
        details->SetInt("x", m.x); details->SetInt("y", m.y);
        details->SetInt("delta_x", value.dx); details->SetInt("delta_y", value.dy);
        details->SetDouble("modifiers", m.modifiers);
        break;
      case Command::kKey:
        kind = "key";
        details->SetInt("type", value.key.type);
        details->SetInt("windows_key_code", value.key.windows_key_code);
        details->SetInt("native_key_code", value.key.native_key_code);
        details->SetDouble("modifiers", value.key.modifiers);
        details->SetInt("character", value.key.character);
        details->SetInt("unmodified_character", value.key.unmodified_character);
        details->SetBool("system", value.key.is_system_key);
        details->SetBool("editable", value.key.focus_on_editable_field);
        break;
      case Command::kFocus:
        kind = "focus";
        details->SetBool("focused", value.focus);
        break;
      case Command::kCaptureLost:
        kind = "capture-lost";
        break;
    }
    *id = alloy::guest::stream::SendTargetInput(stream_, raw.source, document_, generation_,
        surface, raw.time, kind, std::move(details), revocation_read_);
    return *id != 0;
  }

 private:
  void OnUI(Command command, Native value) {
    auto browser = host_->GetBrowser();
    auto regular = regular_.lock();
    if (!regular || retired() || !browser || !browser->IsValid()) return;
    if (command == Command::kMove || command == Command::kLeave || command == Command::kDown ||
        command == Command::kUp || command == Command::kWheel) {
      if (!value.captured && command != Command::kLeave &&
          (value.mouse.x < 0 || value.mouse.y < 0 || value.mouse.x >= surface_.width ||
           value.mouse.y >= surface_.height)) return;
      const int64_t x = int64_t(value.mouse.x) + surface_.x;
      const int64_t y = int64_t(value.mouse.y) + surface_.y;
      if (x < INT_MIN || x > INT_MAX || y < INT_MIN || y > INT_MAX) return;
      value.mouse.x = static_cast<int>(x);
      value.mouse.y = static_cast<int>(y);
    }
    switch (command) {
      case Command::kMove: case Command::kLeave:
        host_->SendMouseMoveEvent(value.mouse, command == Command::kLeave);
        break;
      case Command::kDown: case Command::kUp:
        regular->input.DispatchButton(regular->owner, 0, value.button, identity_, command == Command::kUp,
                                      [host = host_] { host->SendCaptureLostEvent(); });
        host_->SendMouseClickEvent(value.mouse, value.button, command == Command::kUp, value.clicks);
        break;
      case Command::kWheel: host_->SendMouseWheelEvent(value.mouse, value.dx, value.dy); break;
      case Command::kKey:
        regular->input.DispatchKey(regular->owner, 0, identity_, value.key, regular_key_);
        break;
      case Command::kFocus:
        if (!value.focus)
          regular->input.RetireTarget(identity_, [host = host_] { host->SendCaptureLostEvent(); });
        host_->SetFocus(value.focus);
        break;
      case Command::kCaptureLost:
        regular->input.CaptureLost(identity_, [host = host_] { host->SendCaptureLostEvent(); });
        break;
    }
  }

  const CefRefPtr<CefBrowserHost> host_;
  const CefRect surface_;
  const std::weak_ptr<RegularInput> regular_;
  const Input::SendKey regular_key_;
  const CefRefPtr<AlloyGuestStream> stream_;
  const uint64_t view_ = 0, document_ = 0, generation_ = 0, guest_surface_ = 0;
  inline static std::atomic<uint64_t> next_identity_{0};
  const uint64_t id_ = ++next_identity_;
  const std::string identity_ = std::to_string(id_);
  const std::shared_ptr<const base::ScopedFD> revocation_read_;
  base::ScopedFD revocation_write_;
  std::atomic<bool> retired_{false};
  IMPLEMENT_REFCOUNTING(Target);
};

class Result final : public AlloyInputResult {
 public:
  int GetStatus() override { return refused ? (queued ? 3 : 0) : (queued ? 2 : applied); }
  size_t GetInteractionCount() override { return ids.size(); }
  uint64_t GetInteractionId(size_t index) override { return index < ids.size() ? ids[index] : 0; }
  bool Send(Target& target, Command command, const Native& value, const Raw& raw) {
    uint64_t id;
    if (!target.Submit(command, value, raw, &id)) { refused = true; return false; }
    queued = true;
    if (id) ids.push_back(id);
    return true;
  }
  bool applied = false;
 private:
  bool queued = false, refused = false;
  std::vector<uint64_t> ids;
  IMPLEMENT_REFCOUNTING(Result);
};

// XKB and CEF both use evdev+8 for native keyboard codes. VKEY instead
// describes the key in the active layout, independent of modifiers.
int VirtualKey(xkb_keysym_t symbol) {
  if (symbol >= XKB_KEY_a && symbol <= XKB_KEY_z) return 'A' + (symbol - XKB_KEY_a);
  if ((symbol >= XKB_KEY_A && symbol <= XKB_KEY_Z) || (symbol >= XKB_KEY_0 && symbol <= XKB_KEY_9)) return symbol;
  if (symbol >= XKB_KEY_F1 && symbol <= XKB_KEY_F24) return 0x70 + (symbol - XKB_KEY_F1);
  switch (symbol) {
    case XKB_KEY_BackSpace: return 0x08;
    case XKB_KEY_Tab: case XKB_KEY_ISO_Left_Tab: return 0x09;
    case XKB_KEY_Return: case XKB_KEY_KP_Enter: return 0x0d;
    case XKB_KEY_Shift_L: case XKB_KEY_Shift_R: return 0x10;
    case XKB_KEY_Control_L: case XKB_KEY_Control_R: return 0x11;
    case XKB_KEY_Alt_L: case XKB_KEY_Alt_R: return 0x12;
    case XKB_KEY_Caps_Lock: return 0x14;
    case XKB_KEY_Escape: return 0x1b;
    case XKB_KEY_space: return 0x20;
    case XKB_KEY_Page_Up: return 0x21;
    case XKB_KEY_Page_Down: return 0x22;
    case XKB_KEY_End: return 0x23;
    case XKB_KEY_Home: return 0x24;
    case XKB_KEY_Left: return 0x25;
    case XKB_KEY_Up: return 0x26;
    case XKB_KEY_Right: return 0x27;
    case XKB_KEY_Down: return 0x28;
    case XKB_KEY_Insert: return 0x2d;
    case XKB_KEY_Delete: return 0x2e;
    case XKB_KEY_Super_L: return 0x5b;
    case XKB_KEY_Super_R: return 0x5c;
    case XKB_KEY_Num_Lock: return 0x90;
    case XKB_KEY_semicolon: return 0xba;
    case XKB_KEY_equal: return 0xbb;
    case XKB_KEY_comma: return 0xbc;
    case XKB_KEY_minus: return 0xbd;
    case XKB_KEY_period: return 0xbe;
    case XKB_KEY_slash: return 0xbf;
    case XKB_KEY_grave: return 0xc0;
    case XKB_KEY_bracketleft: return 0xdb;
    case XKB_KEY_backslash: return 0xdc;
    case XKB_KEY_bracketright: return 0xdd;
    case XKB_KEY_apostrophe: return 0xde;
    case XKB_KEY_ISO_Level3_Shift: return 0xe1;  // VKEY_ALTGR
    default: return 0;
  }
}

class Seat final : public AlloyInputSeat {
 public:
  ~Seat() override {
    xkb_state_unref(effective_);
    xkb_state_unref(keys_);
    xkb_context_unref(context_);
  }
  CefRefPtr<AlloyInputResult> Feed(CefRefPtr<AlloyInputTarget> target,
                                  CefRefPtr<AlloyRawInput> event) override {
    CefRefPtr<Result> result = new Result;
    if (!event) return result;
    auto& raw = *static_cast<Raw*>(event.get());
    CefRefPtr<Target> where = static_cast<Target*>(target.get());
    if (capture_ && capture_->retired()) ClearPointer();
    if (repeat_target_ && repeat_target_->retired()) CancelRepeat();
    switch (raw.kind) {
      case Raw::kKeymap: result->applied = Load(raw.bytes); return result;
      case Raw::kModifiers: masks_ = raw.masks; ApplyMasks(); result->applied = true; return result;
      case Raw::kRepeat:
        CancelRepeat(); rate_ = raw.rate; delay_ = raw.delay; result->applied = true; return result;
      case Raw::kTick:
        if (repeat_target_ && raw.time >= deadline_) {
          CefRefPtr<Raw> repeat = new Raw(Raw::kKey, repeat_source_, raw.time);
          repeat->code = repeat_code_; repeat->down = true;
          if (SendKey(repeat_target_.get(), *repeat, *result, true))
            deadline_ = Schedule(raw.time, 1000000 / rate_);
          else CancelRepeat();
        } else result->applied = true;
        return result;
      case Raw::kFocus:
        if (!raw.down) {
          LoseCapture(raw, *result);
          CancelRepeat(); ClearKeys(); ResetAxis();
        }
        if (where && !where->retired()) {
          Native value; value.focus = raw.down;
          result->Send(*where, Command::kFocus, value, raw);
        } else result->applied = !raw.down;
        return result;
      case Raw::kCaptureLost:
        LoseCapture(raw, *result);
        return result;
      case Raw::kKey:
        SendKey(where && !where->retired() ? where.get() : nullptr, raw, *result, false);
        return result;
      case Raw::kMotion: case Raw::kButton: case Raw::kAxis:
        break;
    }
    // The app supplies coordinates in the original capture surface until the
    // last button is released. Never route a held press to another surface.
    if (capture_) {
      if (where.get() != capture_.get()) return result;
    }
    if (!where || where->retired() || !Point(raw.x) || !Point(raw.y)) return result;
    Native value;
    value.mouse.x = static_cast<int>(std::floor(raw.x));
    value.mouse.y = static_cast<int>(std::floor(raw.y));
    value.mouse.modifiers = Flags() | buttons_;
    value.captured = buttons_ != 0;
    if (raw.kind == Raw::kMotion) {
      result->Send(*where, raw.action == 2 && !capture_ ? Command::kLeave : Command::kMove, value, raw);
    } else if (raw.kind == Raw::kButton) {
      uint32_t flag = 0;
      switch (raw.code) {
        case BTN_LEFT: value.button = MBT_LEFT; flag = EVENTFLAG_LEFT_MOUSE_BUTTON; break;
        case BTN_MIDDLE: value.button = MBT_MIDDLE; flag = EVENTFLAG_MIDDLE_MOUSE_BUTTON; break;
        case BTN_RIGHT: value.button = MBT_RIGHT; flag = EVENTFLAG_RIGHT_MOUSE_BUTTON; break;
        default: return result;
      }
      if (raw.down == ((buttons_ & flag) != 0)) return result;
      const uint32_t next = raw.down ? (buttons_ | flag) : (buttons_ & ~flag);
      value.mouse.modifiers = Flags() | next;
      auto clicks = clicks_;
      value.clicks = clicks.Button(where->identity(), value.button, value.mouse.x,
                                  value.mouse.y, raw.time, raw.down);
      if (result->Send(*where, raw.down ? Command::kDown : Command::kUp, value, raw)) {
        clicks_ = clicks;
        buttons_ = next;
        capture_ = next ? where : nullptr;
      }
    } else {
      if (axis_target_.get() != where.get() || axis_source_ != raw.action) {
        ResetAxis(); axis_target_ = where; axis_source_ = raw.action;
      }
      value.dx = Delta(raw.axes[0], 0);
      value.dy = Delta(raw.axes[1], 1);
      if (raw.action == 1 || raw.action == 2) value.mouse.modifiers |= EVENTFLAG_PRECISION_SCROLLING_DELTA;
      if (value.dx || value.dy) result->Send(*where, Command::kWheel, value, raw);
      else result->applied = true;
    }
    return result;
  }

  uint64_t GetRepeatDeadlineUs() override {
    if (repeat_target_ && repeat_target_->retired()) CancelRepeat();
    return deadline_;
  }

 private:
  static bool Point(double value) {
    return std::isfinite(value) && value >= INT_MIN && value <= INT_MAX;
  }
  static uint64_t Schedule(uint64_t time, uint64_t interval) {
    return time > UINT64_MAX - interval ? UINT64_MAX : time + interval;
  }
  void CancelRepeat() { repeat_target_ = nullptr; deadline_ = 0; }
  void ClearPointer() { buttons_ = 0; capture_ = nullptr; clicks_ = {}; }
  void LoseCapture(const Raw& raw, Result& result) {
    auto target = capture_;
    ClearPointer();
    if (target && !target->retired()) result.Send(*target, Command::kCaptureLost, Native{}, raw);
    else result.applied = true;
  }
  void ResetAxis() { axis_target_ = nullptr; remainder_ = {}; detents_ = {}; }
  int Delta(const Axis& axis, size_t index) {
    int output = 0;
    if ((axis_source_ == 0 || axis_source_ == 3) && axis.has120) {
      const int64_t steps = (detents_[index] + int64_t(axis.value120)) / 120;
      detents_[index] += int64_t(axis.value120) - steps * 120;
      output = static_cast<int>(-40 * steps);
    } else {
      const double total = remainder_[index] - axis.delta;
      output = static_cast<int>(std::trunc(total));
      remainder_[index] = total - output;
    }
    if (axis.stop) { remainder_[index] = 0; detents_[index] = 0; }
    return output;
  }
  bool Load(const std::string& bytes) {
    CancelRepeat();
    if (!context_) return false;
    auto* map = xkb_keymap_new_from_buffer(context_, bytes.data(), bytes.size(),
        XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!map) return false;
    auto* keys = xkb_state_new(map);
    auto* effective = xkb_state_new(map);
    xkb_keymap_unref(map);
    if (!keys || !effective) { xkb_state_unref(keys); xkb_state_unref(effective); return false; }
    xkb_state_unref(keys_); keys_ = keys;
    xkb_state_unref(effective_); effective_ = effective;
    // Keep delivered key identities, but none of these downs was applied to
    // the new XKB state. A later physical up must not update it as if it were.
    for (auto& [code, press] : held_) press.in_keymap = false;
    masks_ = {};
    return true;
  }
  void ApplyMasks() {
    if (effective_) xkb_state_update_mask(effective_, masks_[0], masks_[1], masks_[2], 0, 0, masks_[3]);
  }
  void ClearKeys() {
    if (keys_) {
      for (const auto& [code, press] : held_)
        if (press.in_keymap) xkb_state_update_key(keys_, code, XKB_KEY_UP);
    }
    held_.clear(); masks_[0] = masks_[1] = 0; ApplyMasks();
  }
  bool Active(const char* name) const {
    return effective_ && xkb_state_mod_name_is_active(effective_, name, XKB_STATE_MODS_EFFECTIVE) > 0;
  }
  uint32_t Flags() const {
    uint32_t flags = 0;
    if (Active(XKB_MOD_NAME_SHIFT)) flags |= EVENTFLAG_SHIFT_DOWN;
    if (Active(XKB_MOD_NAME_CTRL)) flags |= EVENTFLAG_CONTROL_DOWN;
    if (Active(XKB_MOD_NAME_ALT)) flags |= EVENTFLAG_ALT_DOWN;
    if (Active(XKB_MOD_NAME_LOGO)) flags |= EVENTFLAG_COMMAND_DOWN;
    if (Active(XKB_MOD_NAME_CAPS)) flags |= EVENTFLAG_CAPS_LOCK_ON;
    if (Active(XKB_MOD_NAME_NUM)) flags |= EVENTFLAG_NUM_LOCK_ON;
    if (Active("LevelThree")) flags |= EVENTFLAG_ALTGR_DOWN;
    return flags;
  }
  void ApplyKeyTransition(uint32_t code, bool down) {
    const uint32_t before = xkb_state_serialize_mods(keys_, XKB_STATE_MODS_DEPRESSED);
    const uint32_t locks = xkb_state_serialize_mods(keys_, XKB_STATE_MODS_LOCKED);
    xkb_state_update_key(keys_, code, down ? XKB_KEY_DOWN : XKB_KEY_UP);
    const uint32_t after = xkb_state_serialize_mods(keys_, XKB_STATE_MODS_DEPRESSED);
    masks_[0] = (masks_[0] & ~(before ^ after)) | (after & (before ^ after));
    masks_[2] ^= locks ^ xkb_state_serialize_mods(keys_, XKB_STATE_MODS_LOCKED);
    ApplyMasks();
  }
  bool ReleaseKey(Target* target, const Raw& raw, Result& result, uint32_t code) {
    auto held = held_.extract(code);
    if (held.empty()) return false;
    auto& press = held.mapped();
    if (press.in_keymap) ApplyKeyTransition(code, false);
    if (raw.code == repeat_code_) CancelRepeat();
    // Native retirement balances anything delivered to an old target. Never
    // send the physical up (or repeat) through a replacement target.
    if (!target || press.target.get() != target) return false;
    Native value;
    value.key = press.event;
    value.key.type = KEYEVENT_KEYUP;
    value.key.modifiers = Flags();
    value.key.is_system_key = (value.key.modifiers & EVENTFLAG_ALT_DOWN) != 0;
    return result.Send(*target, Command::kKey, value, raw);
  }
  bool SendKey(Target* target, const Raw& raw, Result& result, bool repeated) {
    if (!effective_ || raw.code > KEY_MAX) return false;
    const uint32_t code = raw.code + 8;
    if (!raw.down) return ReleaseKey(target, raw, result, code);
    auto* map = xkb_state_get_keymap(effective_);
    if (!xkb_keymap_key_get_name(map, code)) return false;
    if (!repeated) {
      if (held_.contains(code)) return false;
      ApplyKeyTransition(code, true);
    }
    const auto layout = xkb_state_key_get_layout(effective_, code);
    const xkb_keysym_t* syms = nullptr;
    const auto symbol = xkb_keymap_key_get_syms_by_level(map, code, layout, 0, &syms) == 1 ?
        syms[0] : xkb_state_key_get_one_sym(effective_, code);
    const auto text = xkb_state_key_get_utf32(effective_, code);
    const auto plain = xkb_keysym_to_utf32(symbol);
    Native value;
    value.key.type = KEYEVENT_RAWKEYDOWN;
    value.key.native_key_code = code;
    value.key.windows_key_code = VirtualKey(symbol);
    value.key.modifiers = Flags() | (repeated ? EVENTFLAG_IS_REPEAT : 0);
    value.key.character = text <= 0xffff ? text : 0;
    value.key.unmodified_character = plain <= 0xffff ? plain : 0;
    value.key.is_system_key = (value.key.modifiers & EVENTFLAG_ALT_DOWN) != 0;
    if (!repeated) held_.emplace(code, Press{target, value.key});
    if (!target) return false;
    if (!result.Send(*target, Command::kKey, value, raw)) return false;
    if (!repeated && rate_ && xkb_keymap_key_repeats(map, code)) {
      repeat_code_ = raw.code; repeat_source_ = raw.source; repeat_target_ = target;
      deadline_ = Schedule(raw.time, uint64_t(delay_) * 1000);
    }
    if ((text >= 32 || text == '\r') && text != 127 &&
        !(value.key.modifiers & (EVENTFLAG_CONTROL_DOWN | EVENTFLAG_COMMAND_DOWN))) {
      value.key.type = KEYEVENT_CHAR;
      auto send = [&](uint16_t unit) {
        value.key.character = value.key.windows_key_code = unit;
        return result.Send(*target, Command::kKey, value, raw);
      };
      if (text <= 0xffff) return send(text);
      return send(0xd800 + ((text - 0x10000) >> 10)) && send(0xdc00 + (text & 1023));
    }
    return true;
  }

  xkb_context* const context_ = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  xkb_state* keys_ = nullptr;
  xkb_state* effective_ = nullptr;
  std::array<uint32_t, 4> masks_{};
  struct Press { CefRefPtr<Target> target; CefKeyEvent event; bool in_keymap = true; };
  std::map<uint32_t, Press> held_;
  CefRefPtr<Target> capture_, axis_target_, repeat_target_;
  alloy::guest::stream::ClickSequence clicks_;
  uint32_t buttons_ = 0, repeat_code_ = 0;
  int axis_source_ = 4, rate_ = 0, delay_ = 0;
  std::array<double, 2> remainder_{};
  std::array<int64_t, 2> detents_{};
  CefString repeat_source_;
  uint64_t deadline_ = 0;
  IMPLEMENT_REFCOUNTING(Seat);
};
}  // namespace

CefRefPtr<AlloyInputSeat> AlloyCreateInputSeat() { return new Seat; }
CefRefPtr<AlloyInputTarget> AlloyCreateBrowserInputTarget(CefRefPtr<CefBrowserHost> host,
                                                        const CefRect& surface) {
  if (!CEF_CURRENTLY_ON_UIT() || !host || !host->IsWindowRenderingDisabled() ||
      surface.width <= 0 || surface.height <= 0) return nullptr;
  auto browser = host->GetBrowser();
  if (!browser || !browser->IsValid()) return nullptr;
  auto input = RegularInputOwner::Get(browser);
  auto key = BindNativeKey(browser);
  if (!input || !key) return nullptr;
  return new Target(std::move(host), surface, input, std::move(key));
}
CefRefPtr<AlloyInputTarget> AlloyCreateGuestInputTarget(CefRefPtr<AlloyGuestStream> stream,
                                                        CefRefPtr<AlloyGuestFrame> frame) {
  if (!alloy::guest::stream::CanTargetFrame(stream, frame))
    return nullptr;
  int pipe[2];
  if (pipe2(pipe, O_CLOEXEC | O_NONBLOCK) != 0) return nullptr;
  return new Target(std::move(stream), frame->GetViewId(), frame->GetDocumentId(),
                    frame->GetGeneration(), frame->GetSurface(), base::ScopedFD(pipe[0]),
                    base::ScopedFD(pipe[1]));
}
CefRefPtr<AlloyRawInput> AlloyInputKeymap(const void* bytes, size_t size) {
  if (!bytes || !size || size > 16 * 1024 * 1024) return nullptr;
  auto* text = static_cast<const char*>(bytes);
  CefRefPtr<Raw> value = new Raw(Raw::kKeymap);
  value->bytes.assign(text, text[size - 1] ? size : size - 1);
  return value;
}
CefRefPtr<AlloyRawInput> AlloyInputModifiers(uint32_t depressed, uint32_t latched,
                                            uint32_t locked, uint32_t group) {
  CefRefPtr<Raw> value = new Raw(Raw::kModifiers);
  value->masks = {depressed, latched, locked, group};
  return value;
}
CefRefPtr<AlloyRawInput> AlloyInputKey(const CefString& source, uint64_t time,
                                     uint32_t key, bool down) {
  CefRefPtr<Raw> value = new Raw(Raw::kKey, source, time);
  value->code = key; value->down = down;
  return value;
}
CefRefPtr<AlloyRawInput> AlloyInputMotion(const CefString& source, uint64_t time, int action,
                                        double x, double y) {
  if (action < 0 || action > 2) return nullptr;
  CefRefPtr<Raw> value = new Raw(Raw::kMotion, source, time);
  value->action = action; value->x = x; value->y = y;
  return value;
}
CefRefPtr<AlloyRawInput> AlloyInputButton(const CefString& source, uint64_t time,
                                        uint32_t button, bool down, double x, double y) {
  CefRefPtr<Raw> value = new Raw(Raw::kButton, source, time);
  value->code = button; value->down = down; value->x = x; value->y = y;
  return value;
}
CefRefPtr<AlloyRawInput> AlloyInputAxis(const CefString& source, uint64_t time, int axis_source,
    double x, double y, double dx, bool has_x120, int x120, bool stop_x,
    double dy, bool has_y120, int y120, bool stop_y) {
  if (axis_source < 0 || axis_source > 4 || !std::isfinite(dx) || !std::isfinite(dy) ||
      std::abs(dx) > INT_MAX - 1 || std::abs(dy) > INT_MAX - 1) return nullptr;
  CefRefPtr<Raw> value = new Raw(Raw::kAxis, source, time);
  value->action = axis_source; value->x = x; value->y = y;
  value->axes = {Axis{dx, has_x120, x120, stop_x}, Axis{dy, has_y120, y120, stop_y}};
  return value;
}
CefRefPtr<AlloyRawInput> AlloyInputFocus(const CefString& source, uint64_t time,
                                       bool focused, bool capture_lost) {
  CefRefPtr<Raw> value = new Raw(capture_lost ? Raw::kCaptureLost : Raw::kFocus, source, time);
  value->down = focused;
  return value;
}
CefRefPtr<AlloyRawInput> AlloyInputRepeat(int rate, int delay) {
  if (rate < 0 || rate > 1000000 || delay < 0) return nullptr;
  CefRefPtr<Raw> value = new Raw(Raw::kRepeat);
  value->rate = rate; value->delay = delay;
  return value;
}
CefRefPtr<AlloyRawInput> AlloyInputRepeatTick(uint64_t time) { return new Raw(Raw::kTick, {}, time); }
