// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_BROWSER_MICROPHONE_TRANSPORT_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_BROWSER_MICROPHONE_TRANSPORT_H_

#include <memory>

namespace alloy::capture {

class MicrophoneTransport;
class PlayoutReferenceTransport;

// A UI-sequence transport through the browser's AudioService connection.
std::unique_ptr<MicrophoneTransport> CreateBrowserMicrophoneTransport();
// The same, for a playout reference (v3 section 5).
std::unique_ptr<PlayoutReferenceTransport>
CreateBrowserPlayoutReferenceTransport();

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_BROWSER_MICROPHONE_TRANSPORT_H_
