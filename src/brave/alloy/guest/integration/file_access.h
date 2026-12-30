// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_INTEGRATION_FILE_ACCESS_H_
#define BRAVE_ALLOY_GUEST_INTEGRATION_FILE_ACCESS_H_

#include <algorithm>
#include <optional>
#include <string_view>

namespace alloy::guest::integration {

// What a file operation needs from the app's CanRead() and CanWrite().
struct FileAccess {
  bool read = false;
  bool write = false;
  friend bool operator==(const FileAccess&, const FileAccess&) = default;
};

// The one list for the guest, which refuses early, and for the library in the
// app's process, which does not rely on the guest. |write| and |create| are the
// operation's own flags. No value: there is no such operation.
inline std::optional<FileAccess> RequiredFileAccess(std::string_view operation,
                                                    bool write,
                                                    bool create) {
  constexpr std::string_view kReads[] = {"read", "entries", "child-file",
                                         "child-directory"};
  constexpr std::string_view kWrites[] = {
      "open-write", "write",       "truncate", "close", "abort",
      "remove",     "child-entry", "rename",   "move"};
  constexpr std::string_view kNeither[] = {"stat", "compare", "resolve"};
  const auto in = [&](const auto& list) {
    return std::ranges::contains(list, operation);
  };
  const bool permission = operation == "permission";
  if (!permission && !in(kReads) && !in(kWrites) && !in(kNeither)) {
    return std::nullopt;
  }
  return FileAccess{in(kReads) || (permission && !write),
                    in(kWrites) || (permission && write) || create};
}

// Whether the operation also changes the entry it names as its destination.
inline bool ChangesDestination(std::string_view operation) {
  return operation == "rename" || operation == "move";
}

}  // namespace alloy::guest::integration

#endif  // BRAVE_ALLOY_GUEST_INTEGRATION_FILE_ACCESS_H_
