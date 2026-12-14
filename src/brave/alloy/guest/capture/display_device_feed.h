// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_DISPLAY_DEVICE_FEED_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_DISPLAY_DEVICE_FEED_H_

#include "base/functional/callback.h"
#include "base/memory/ref_counted.h"
#include "base/memory/scoped_refptr.h"
#include "base/memory/weak_ptr.h"
#include "base/synchronization/lock.h"
#include "base/task/sequenced_task_runner.h"
#include "base/thread_annotations.h"

namespace alloy::capture {

// Shared by one display stream's UI endpoint and its launched device. Device
// work is posted to the device's own sequence, in submission order, so frames,
// mute changes, and stream ending reach Chromium's receiver in the order the
// app produced them.
class DisplayDeviceFeed : public base::RefCountedThreadSafe<DisplayDeviceFeed> {
 public:
  class Device {
   public:
    virtual ~Device() = default;
    virtual void OnMuted(bool muted) = 0;
    virtual void OnEnded() = 0;
  };

  using DeviceTask = base::OnceCallback<void(Device&)>;

  DisplayDeviceFeed(scoped_refptr<base::SequencedTaskRunner> ui_runner,
                    base::RepeatingClosure refresh_on_ui);

  // Device sequence. Returns false if End() has already run; otherwise binds
  // this device and writes the current mute state into |initial_muted| so the
  // caller can replay a pre-attach mute before any posted frame task runs.
  bool Attach(base::WeakPtr<Device> device, bool* initial_muted);
  void Detach();
  void RequestRefresh();

  // UI sequence. False, and |task| is dropped, before launch or after End().
  bool Post(DeviceTask task);
  // UI sequence. Stores |muted| and, when attached and live, delivers it on
  // the same ordered path as Post().
  void SetMuted(bool muted);
  // UI sequence. Atomically marks ended_ and, when attached, posts OnEnded().
  // Idempotent.
  void End();

 private:
  friend class base::RefCountedThreadSafe<DisplayDeviceFeed>;
  ~DisplayDeviceFeed();

  const scoped_refptr<base::SequencedTaskRunner> ui_;
  const base::RepeatingClosure refresh_on_ui_;
  base::Lock lock_;
  scoped_refptr<base::SequencedTaskRunner> device_runner_ GUARDED_BY(lock_);
  base::WeakPtr<Device> device_ GUARDED_BY(lock_);
  bool muted_ GUARDED_BY(lock_) = false;
  bool ended_ GUARDED_BY(lock_) = false;
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_DISPLAY_DEVICE_FEED_H_
