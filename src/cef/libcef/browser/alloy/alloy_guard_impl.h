// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CEF_LIBCEF_BROWSER_ALLOY_ALLOY_GUARD_IMPL_H_
#define CEF_LIBCEF_BROWSER_ALLOY_ALLOY_GUARD_IMPL_H_

#include <array>

#include "base/functional/callback_forward.h"
#include "cef/include/alloy/alloy_guard.h"

namespace alloy::guard {

using TrafficStates = std::array<CefRefPtr<AlloyTrafficSettingState>, 4>;
using BlockEventDelivery = base::RepeatingCallback<void(
    CefRefPtr<AlloyBlockEvent>, base::OnceClosure)>;

CefRefPtr<AlloyTrafficSettingState> MakeTrafficSettingState(
    bool enabled, bool managed, bool user_modifiable);
CefRefPtr<AlloyTrafficSettings> MakeTrafficSettings(TrafficStates states);
CefRefPtr<AlloyBlockEvent> MakeBlockEvent(
    alloy_traffic_class_t traffic_class,
    alloy_block_reason_t reason,
    CefString url_or_host,
    CefString entry_point,
    uint32_t dropped_before,
    uint64_t view_id,
    uint64_t document_id);
// Supply the acknowledgement only after the final consumer finishes.
bool ObserveBlockEvents(CefRefPtr<CefRequestContext> context,
                        BlockEventDelivery observer);

}  // namespace alloy::guard
#endif  // CEF_LIBCEF_BROWSER_ALLOY_ALLOY_GUARD_IMPL_H_
