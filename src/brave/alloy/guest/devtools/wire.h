// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_DEVTOOLS_WIRE_H_
#define BRAVE_ALLOY_GUEST_DEVTOOLS_WIRE_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "brave/alloy/guest/devtools/chunker.h"

namespace alloy::guest::devtools {

// Calls (app to guest).
inline constexpr char kAttachOperation[] = "attach";
inline constexpr char kSendPartOperation[] = "send-part";
inline constexpr char kDetachOperation[] = "detach";
// Events (guest to app).
inline constexpr char kMessagePartEvent[] = "message-part";
inline constexpr char kDetachedEvent[] = "detached";

// Every payload names its attachment, a per-view number the app side counts
// up from one. Parts still in flight for a stopped attachment can therefore
// never reach the one that replaced it.
std::string PackAttachment(uint64_t attachment);
std::optional<uint64_t> UnpackAttachment(const std::string& payload);

struct MessagePart {
  uint64_t attachment = 0;
  CdpChunk chunk;
};
bool PackMessagePart(const MessagePart& part, std::string* payload);
std::optional<MessagePart> UnpackMessagePart(const std::string& payload);

// One whole message as ordered, packed parts. Nullopt when it's too large.
std::optional<std::vector<std::string>> PackMessage(uint64_t attachment,
                                                    uint64_t sequence,
                                                    std::string_view message);

}  // namespace alloy::guest::devtools

#endif  // BRAVE_ALLOY_GUEST_DEVTOOLS_WIRE_H_
