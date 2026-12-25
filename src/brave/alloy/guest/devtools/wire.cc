// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/devtools/wire.h"

#include <utility>

#include "brave/alloy/guest/protocol/session.h"
#include "brave/alloy/guest/session/extensions.h"

namespace alloy::guest::devtools {

std::string PackAttachment(uint64_t attachment) {
  return std::to_string(attachment);
}

std::optional<uint64_t> UnpackAttachment(const std::string& payload) {
  uint64_t attachment = 0;
  if (!ParseUnsigned(payload, &attachment) || !attachment) {
    return std::nullopt;
  }
  return attachment;
}

bool PackMessagePart(const MessagePart& part, std::string* payload) {
  return part.attachment && part.chunk.sequence &&
         PackFields({std::to_string(part.attachment),
                     std::to_string(part.chunk.sequence),
                     std::to_string(part.chunk.total_size),
                     std::to_string(part.chunk.offset), part.chunk.data},
                    payload);
}

std::optional<MessagePart> UnpackMessagePart(const std::string& payload) {
  std::vector<std::string> fields;
  MessagePart part;
  uint64_t total = 0;
  uint64_t offset = 0;
  if (!UnpackFields(payload, 5, &fields) ||
      !ParseUnsigned(fields[0], &part.attachment) || !part.attachment ||
      !ParseUnsigned(fields[1], &part.chunk.sequence) ||
      !part.chunk.sequence || !ParseUnsigned(fields[2], &total) ||
      !ParseUnsigned(fields[3], &offset)) {
    return std::nullopt;
  }
  part.chunk.total_size = total;
  part.chunk.offset = offset;
  part.chunk.data = std::move(fields[4]);
  return part;
}

std::optional<std::vector<std::string>> PackMessage(uint64_t attachment,
                                                    uint64_t sequence,
                                                    std::string_view message) {
  auto chunks = SplitCdpPayload(sequence, message);
  if (!chunks) {
    return std::nullopt;
  }
  std::vector<std::string> parts;
  parts.reserve(chunks->size());
  for (auto& chunk : *chunks) {
    std::string payload;
    if (!PackMessagePart({attachment, std::move(chunk)}, &payload)) {
      return std::nullopt;
    }
    parts.push_back(std::move(payload));
  }
  return parts;
}

}  // namespace alloy::guest::devtools
