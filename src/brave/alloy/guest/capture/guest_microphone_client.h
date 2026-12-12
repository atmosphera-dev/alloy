// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_CLIENT_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_CLIENT_H_

#include "base/task/sequenced_task_runner.h"
#include "brave/alloy/guest/capture/microphone_broker.h"
#include "brave/alloy/guest/session/extensions.h"

class AlloyGuestView;

namespace alloy::capture {

// Internal bridge to a provider on the named app sequence. Only the exact
// ViewImpl's endpoint can attach the bridge. |ready| runs on |runner|.
bool BindGuestMicrophone(guest::ExtensionEndpoint endpoint,
                         scoped_refptr<base::SequencedTaskRunner> runner,
                         std::shared_ptr<MicrophoneProvider> provider,
                         std::vector<MicrophoneDevice> catalog,
                         std::function<void(bool)> ready);

// Defined only in Verify; |view| is the native object unwrapped from OnReady.
bool BindGuestViewMicrophoneForTest(
    AlloyGuestView* view,
    scoped_refptr<base::SequencedTaskRunner> runner,
    std::shared_ptr<MicrophoneProvider> provider,
    std::vector<MicrophoneDevice> catalog,
    std::function<void(bool)> ready);

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_CLIENT_H_
