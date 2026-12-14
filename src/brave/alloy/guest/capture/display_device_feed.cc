// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/display_device_feed.h"

#include <utility>

#include "base/functional/bind.h"
#include "base/location.h"

namespace alloy::capture {

DisplayDeviceFeed::DisplayDeviceFeed(
    scoped_refptr<base::SequencedTaskRunner> ui_runner,
    base::RepeatingClosure refresh_on_ui)
    : ui_(std::move(ui_runner)), refresh_on_ui_(std::move(refresh_on_ui)) {}

DisplayDeviceFeed::~DisplayDeviceFeed() = default;

bool DisplayDeviceFeed::Attach(base::WeakPtr<Device> device,
                               bool* initial_muted) {
  base::AutoLock lock(lock_);
  if (ended_) {
    return false;
  }
  device_runner_ = base::SequencedTaskRunner::GetCurrentDefault();
  device_ = std::move(device);
  if (initial_muted) {
    *initial_muted = muted_;
  }
  return true;
}

void DisplayDeviceFeed::Detach() {
  base::AutoLock lock(lock_);
  device_runner_.reset();
  device_.reset();
}

void DisplayDeviceFeed::RequestRefresh() {
  ui_->PostTask(FROM_HERE, refresh_on_ui_);
}

bool DisplayDeviceFeed::Post(DeviceTask task) {
  base::AutoLock lock(lock_);
  if (ended_ || !device_runner_) {
    return false;
  }
  return device_runner_->PostTask(
      FROM_HERE,
      base::BindOnce(
          [](base::WeakPtr<Device> device, DeviceTask task) {
            if (device) {
              std::move(task).Run(*device);
            }
          },
          device_, std::move(task)));
}

void DisplayDeviceFeed::SetMuted(bool muted) {
  base::AutoLock lock(lock_);
  muted_ = muted;
  if (ended_ || !device_runner_) {
    return;
  }
  device_runner_->PostTask(
      FROM_HERE,
      base::BindOnce(
          [](base::WeakPtr<Device> device, bool muted) {
            if (device) {
              device->OnMuted(muted);
            }
          },
          device_, muted));
}

void DisplayDeviceFeed::End() {
  base::AutoLock lock(lock_);
  if (ended_) {
    return;
  }
  ended_ = true;
  if (!device_runner_) {
    return;
  }
  device_runner_->PostTask(
      FROM_HERE,
      base::BindOnce(
          [](base::WeakPtr<Device> device) {
            if (device) {
              device->OnEnded();
            }
          },
          device_));
}

}  // namespace alloy::capture
