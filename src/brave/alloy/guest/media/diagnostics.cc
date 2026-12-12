// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/diagnostics.h"

#include <algorithm>
#include <string_view>

#include "base/strings/string_number_conversions.h"
#include "brave/alloy/guest/protocol/session.h"
#include "media/base/media_log_record.h"

namespace alloy::guest::media {
namespace {

constexpr std::string_view kStates[] = {
    "kPlay", "kPause", "kEnded", "kSuspended", "kWebMediaPlayerCreated",
    "kWebMediaPlayerDestroyed", "kPipelineStateChange", "kBufferingStateChanged",
};
constexpr std::string_view kDecoders[] = {"kAudioDecoderName", "kVideoDecoderName"};
constexpr std::string_view kPlatform[] = {"kIsPlatformAudioDecoder", "kIsPlatformVideoDecoder"};
constexpr std::string_view kTracks[] = {"kAudioTracks", "kVideoTracks"};
constexpr std::string_view kBuffering[] = {
    "audio_buffering_state", "video_buffering_state", "pipeline_buffering_state",
};

bool Label(std::string_view value) {
  // Native names are short ASCII labels, not arbitrary log messages. Reject
  // URLs, quoted text, paths and control characters on both sides of the wire.
  return !value.empty() && value.size() <= 80 &&
         value.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                 "0123456789_- .()") == std::string_view::npos;
}

bool ValidFields(std::string_view field, const std::string& value,
                 const std::string& detail) {
  if (field == "status" || field == "cause") {
    int code = 0;
    return Label(value) && base::StringToInt(detail, &code) && code > 0;
  }
  if (std::ranges::contains(kPlatform, field))
    return (value == "true" || value == "false") && detail.empty();
  if (std::ranges::contains(kDecoders, field) || std::ranges::contains(kTracks, field) ||
      field == "kPipelineStateChange")
    return Label(value) && detail.empty();
  if (std::ranges::contains(kBuffering, field))
    return (value == "BUFFERING_HAVE_NOTHING" || value == "BUFFERING_HAVE_ENOUGH") &&
           (detail.empty() || Label(detail));
  return std::ranges::contains(kStates, field) && field != "kBufferingStateChanged" &&
         value.empty() && detail.empty();
}

}  // namespace

std::vector<std::string> EncodeDiagnostics(int render_process_id,
                                          const ::media::MediaLogRecord& record) {
  std::vector<std::string> rows;
  if (render_process_id <= 0 || record.time.is_null())
    return rows;
  const auto process = base::NumberToString(render_process_id);
  const auto player = base::NumberToString(record.id.GetUnsafeValue());
  const auto time = base::NumberToString(record.time.since_origin().InMicroseconds());
  const auto add = [&](std::string_view field, const std::string& value = {},
                       const std::string& detail = {}) {
    std::string payload;
    if (ValidFields(field, value, detail) &&
        PackFields({process, player, time, std::string(field), value, detail}, &payload))
      rows.push_back(std::move(payload));
  };
  const auto add_status = [&](std::string_view field, const base::DictValue& status) {
    const auto* group = status.FindString("group");
    const auto code = status.FindInt("code");
    // Chromium TypedStatus serializes the group as Group::ReadableCode (or
    // Group::number). Keep the group and the separate authoritative code.
    if (group && code)
      add(field, group->substr(0, group->find("::")), base::NumberToString(*code));
  };
  using Type = ::media::MediaLogRecord::Type;
  switch (record.type) {
    case Type::kMediaStatus:
      add_status("status", record.params);
      if (!rows.empty()) {
        if (const auto* cause = record.params.FindDict("cause"))
          add_status("cause", *cause);
      }
      break;
    case Type::kMediaPropertyChange:
      for (auto name : kDecoders) {
        if (const auto* value = record.params.FindString(name))
          add(name, *value);
      }
      for (auto name : kPlatform) {
        if (auto value = record.params.FindBool(name))
          add(name, *value ? "true" : "false");
      }
      for (auto name : kTracks) {
        if (const auto* tracks = record.params.FindList(name)) {
          for (const auto& track : *tracks) {
            const auto* config = track.GetIfDict();
            if (const auto* codec = config ? config->FindString("codec") : nullptr)
              add(name, *codec);
          }
        }
      }
      break;
    case Type::kMediaEventTriggered: {
      const auto* event = record.params.FindString("event");
      if (!event)
        break;
      if (*event == "kPipelineStateChange") {
        if (const auto* state = record.params.FindString("pipeline_state"))
          add(*event, *state);
      } else if (*event == "kBufferingStateChanged") {
        for (auto name : kBuffering) {
          if (const auto* buffering = record.params.FindDict(name)) {
            const auto* state = buffering->FindString("state");
            const auto* reason = buffering->FindString("reason");
            if (state)
              add(name, *state, reason ? *reason : "");
          }
        }
      } else if (std::ranges::contains(kStates, *event)) {
        add(*event);
      }
      break;
    }
    case Type::kMessage:
      // Free-form error strings can contain page URLs or source details.
      break;
  }
  return rows;
}

std::optional<std::string> DiagnosticJson(const std::string& payload) {
  std::vector<std::string> fields;
  // Six length prefixes, bounded labels and three integral fields.
  if (payload.size() > 256 || !UnpackFields(payload, 6, &fields))
    return std::nullopt;
  const auto& kind = fields[3];
  const auto& value = fields[4];
  const auto& detail = fields[5];
  int pid;
  uint64_t player_id;
  int64_t time_ticks_us;
  if (!base::StringToInt(fields[0], &pid) || pid <= 0 ||
      !base::StringToUint64(fields[1], &player_id) ||
      !base::StringToInt64(fields[2], &time_ticks_us) || time_ticks_us <= 0 ||
      !ValidFields(kind, value, detail))
    return std::nullopt;
  // Convert numbers back to their canonical JSON spelling; labels are validated
  // above to contain no JSON or framing characters.
  std::string json = "{\"render_process_id\":" + base::NumberToString(pid) +
      ",\"player_id\":" + base::NumberToString(player_id) +
      ",\"time_ticks_us\":" + base::NumberToString(time_ticks_us) +
      ",\"event\":\"" + kind + '"';
  if (kind == "status" || kind == "cause") {
    int code = 0;
    base::StringToInt(detail, &code);
    json += ",\"group\":\"" + value + "\",\"code\":" + base::NumberToString(code);
  } else if (std::ranges::contains(kPlatform, kind)) {
    json += ",\"value\":" + value;
  } else if (!value.empty()) {
    json += ",\"value\":\"" + value + '"';
    if (!detail.empty())
      json += ",\"reason\":\"" + detail + '"';
  }
  return json + '}';
}

}  // namespace alloy::guest::media
