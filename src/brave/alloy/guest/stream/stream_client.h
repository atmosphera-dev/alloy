// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_STREAM_STREAM_CLIENT_H_
#define BRAVE_ALLOY_GUEST_STREAM_STREAM_CLIENT_H_
#include "brave/alloy/guest/session/extensions.h"
#include "brave/alloy/guest/session/view_adoption.h"
#include "brave/alloy/guest/media/gpu_lease.h"
#include "cef/include/alloy/alloy_guest_stream.h"
namespace alloy::guest::stream {
using GpuFrameImport = decltype(&media::ImportGpuFrame);
CefRefPtr<AlloyGuestStream> MakeClient(ExtensionEndpoint endpoint, ViewAdoption adopt,
    GpuFrameImport import = media::ImportGpuFrame,
    media::FenceProbe probe = media::ProbeSyncFile);
// SDK seat target identity check. Does not change admission or receipts for
// low-level Send* calls; the guest owner still checks at native dispatch.
bool IsInputEpochCurrent(CefRefPtr<AlloyGuestStream> stream, uint64_t view,
                         uint64_t document, uint64_t generation);
bool CanTargetFrame(CefRefPtr<AlloyGuestStream> stream, CefRefPtr<AlloyGuestFrame> frame);
uint64_t SendTargetInput(CefRefPtr<AlloyGuestStream> stream, const CefString& source,
    uint64_t document, uint64_t generation, uint64_t surface, uint64_t capture,
    const char* kind, CefRefPtr<CefDictionaryValue> details,
    std::shared_ptr<const std::atomic<bool>> cancelled = {});
}  // namespace alloy::guest::stream
#endif
