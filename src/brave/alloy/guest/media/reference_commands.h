// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_COMMANDS_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_COMMANDS_H_
#include <atomic>
#include <istream>
namespace alloy::reference {
template <typename... Operands>
bool ReadNumericOperands(std::istream& input, Operands&... operands) {
  return static_cast<bool>((input >> ... >> operands));
}
template <typename Start>
bool StartReportedPlayback(std::atomic<bool>& reporting_interactive,
                           bool interactive, const Start& start) {
  if (!interactive) return start();
  // Startup can already deliver interactive callbacks. Publish provisionally
  // and restore the previous reporting mode if no player was started.
  const bool previous = reporting_interactive.exchange(true);
  if (start()) return true;
  reporting_interactive = previous;
  return false;
}
}  // namespace alloy::reference
#endif
