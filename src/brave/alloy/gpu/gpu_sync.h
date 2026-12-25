// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GPU_GPU_SYNC_H_
#define BRAVE_ALLOY_GPU_GPU_SYNC_H_

#include <functional>
#include <memory>
#include <vector>

#include <poll.h>

#include "base/files/scoped_file.h"

struct sync_file_info;

namespace alloy::gpu {

enum class FenceState { kPending, kComplete, kError };

bool IsSyncFile(int fd);
FenceState ProbeSyncFile(int fd);

namespace internal {
FenceState ProbeSyncFileWith(int fd, decltype(&poll) poll_fence,
                             bool (*info)(int, sync_file_info*));
}

using FenceProbe = std::function<FenceState(int)>;

// One retirement worker per instance: each guest stream owns one, while regular
// GPU frame bindings share one process-owned instance. Holds descriptors until
// every consumer fence has ended, by completing or by failing, or retirement
// explicitly stops. `done` runs once: true only if all fences completed.
// Stop and destruction never wait on fences. Failure/stop is not permission
// to reuse producer storage.
class GpuRetirements {
 public:
  explicit GpuRetirements(FenceProbe probe = ProbeSyncFile);
  ~GpuRetirements();
  void Stop();
  GpuRetirements(const GpuRetirements&) = delete;
  GpuRetirements& operator=(const GpuRetirements&) = delete;
  void Retire(std::vector<base::ScopedFD> resources,
              std::vector<base::ScopedFD> fences,
              std::function<void(bool)> done);

 private:
  struct State;
  std::shared_ptr<State> state_;
};

}  // namespace alloy::gpu

#endif  // BRAVE_ALLOY_GPU_GPU_SYNC_H_
