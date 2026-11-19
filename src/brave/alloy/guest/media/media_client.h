// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_MEDIA_CLIENT_H_
#define BRAVE_ALLOY_GUEST_MEDIA_MEDIA_CLIENT_H_
#include "brave/alloy/guest/session/extensions.h"
#include "cef/include/alloy/alloy_guest_media.h"
namespace alloy::guest::media {
CefRefPtr<AlloyGuestMedia> MakeClient(ExtensionEndpoint endpoint);
}  // namespace alloy::guest::media
#endif
