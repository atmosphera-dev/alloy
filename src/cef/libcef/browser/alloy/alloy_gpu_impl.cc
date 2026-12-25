// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "cef/libcef/browser/alloy/alloy_gpu_impl.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "base/callback_list.h"
#include "base/command_line.h"
#include "base/functional/bind.h"
#include "base/memory/ref_counted.h"
#include "base/no_destructor.h"
#include "base/process/alloy_guest_runtime.h"
#include "base/synchronization/lock.h"
#include "base/task/sequenced_task_runner.h"
#include "base/task/thread_pool.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "brave/alloy/gpu/gpu_buffer.h"
#include "brave/alloy/gpu/gpu_recovery.h"
#include "brave/alloy/gpu/gpu_sync.h"
#include "brave/alloy/gpu/gpu_types.h"
#include "brave/alloy/gpu/osr_frame_state.h"
#include "brave/alloy/guest/media/reference_time_bridge.h"
#include "cef/include/alloy/alloy_gpu.h"
#include "cef/libcef/browser/alloy/alloy_browser_host_impl.h"
#include "cef/libcef/browser/browser_host_base.h"
#include "cef/libcef/browser/thread_util.h"
#include "cef/libcef/common/api_version_util.h"
#include "content/browser/gpu/gpu_data_manager_impl.h"
#include "content/browser/gpu/gpu_process_host.h"

namespace {

using alloy::gpu::GpuRecovery;
using alloy::gpu::OsrFrameMeta;
using alloy::gpu::OsrFrameSession;
using alloy::gpu::OsrGpuMode;

static_assert(static_cast<int>(OsrGpuMode::kGpu) ==
              static_cast<int>(ALLOY_GPU_FRAME_MODE_GPU));
static_assert(static_cast<int>(OsrGpuMode::kCpuFallback) ==
              static_cast<int>(ALLOY_GPU_FRAME_MODE_CPU_FALLBACK));
static_assert(static_cast<int>(OsrGpuMode::kCpuOnly) ==
              static_cast<int>(ALLOY_GPU_FRAME_MODE_CPU_ONLY));

constexpr int kDefaultCrashLimit = 3;
constexpr base::TimeDelta kDefaultForgiveness = base::Minutes(5);
constexpr base::TimeDelta kRecoveryPollInterval = base::Milliseconds(100);

alloy_gpu_frame_mode_t ToPublicMode(OsrGpuMode mode) {
  return static_cast<alloy_gpu_frame_mode_t>(mode);
}

GpuRecovery::Service ToRecoveryService(
    const content::GpuProcessHost::AlloyGuestService& service) {
  return {service.id, static_cast<int>(service.mode), service.native_pictures};
}

GpuRecovery::Budget ToRecoveryBudget(
    const content::GpuProcessHost::AlloyGuestService& service) {
  return {service.crash_limit > 0 ? service.crash_limit : kDefaultCrashLimit,
          service.forgiveness.is_positive() ? service.forgiveness
                                            : kDefaultForgiveness};
}

class BrowserRegistry {
 public:
  bool Claim(int browser_id) {
    base::AutoLock lock(lock_);
    return bound_.insert(browser_id).second;
  }
  void Release(int browser_id) {
    base::AutoLock lock(lock_);
    bound_.erase(browser_id);
  }

 private:
  base::Lock lock_;
  std::set<int> bound_ GUARDED_BY(lock_);
};

BrowserRegistry& Registry() {
  static base::NoDestructor<BrowserRegistry> registry;
  return *registry;
}

// Keep one process-owned retirement worker so release fences registered on
// AlloyGpuBuffer outlive both binding teardown and the last public reference.
std::shared_ptr<alloy::gpu::GpuRetirements> SharedRetirements() {
  static base::NoDestructor<std::shared_ptr<alloy::gpu::GpuRetirements>>
      retirements(std::make_shared<alloy::gpu::GpuRetirements>());
  return *retirements;
}

class OsrFrameImpl final : public AlloyOsrFrame {
 public:
  OsrFrameImpl(OsrFrameMeta meta,
               std::vector<uint8_t> pixels,
               std::function<void()> release)
      : meta_(meta), pixels_(std::move(pixels)), release_(std::move(release)) {}

  OsrFrameImpl(OsrFrameMeta meta, CefRefPtr<AlloyGpuBuffer> gpu_buffer)
      : meta_(meta), gpu_buffer_(std::move(gpu_buffer)) {}

  CefRefPtr<AlloyGpuBuffer> GetGpuBuffer() override { return gpu_buffer_; }
  uint64_t GetSurface() override { return meta_.surface; }
  uint64_t GetSequence() override { return meta_.sequence; }
  uint64_t GetDroppedCount() override { return meta_.dropped; }
  int64_t GetSourceTimeUs() override { return meta_.source_time_us; }
  int GetWidth() override { return meta_.width; }
  int GetHeight() override { return meta_.height; }
  size_t GetStride() override { return meta_.stride; }
  size_t GetByteSize() override { return meta_.byte_size; }

  size_t ReadPixels(void* buffer, size_t buffer_size, size_t offset) override {
    if (gpu_buffer_ || !buffer || offset >= pixels_.size()) {
      return 0;
    }
    const size_t count = std::min(buffer_size, pixels_.size() - offset);
    if (count > 0) {
      memcpy(buffer, pixels_.data() + offset, count);
    }
    return count;
  }

 private:
  ~OsrFrameImpl() override {
    if (release_) {
      release_();
    }
  }

  const OsrFrameMeta meta_;
  const CefRefPtr<AlloyGpuBuffer> gpu_buffer_;
  const std::vector<uint8_t> pixels_;
  std::function<void()> release_;
  IMPLEMENT_REFCOUNTING(OsrFrameImpl);
};

class BindingCore final : public base::RefCountedThreadSafe<BindingCore> {
 public:
  BindingCore(int browser_id,
              CefRefPtr<CefBrowser> browser,
              CefRefPtr<AlloyOsrFrameHandler> handler,
              std::string render_node,
              uint32_t frame_slots,
              uint64_t byte_budget)
      : browser_id_(browser_id),
        browser_(std::move(browser)),
        handler_(std::move(handler)),
        render_node_(std::move(render_node)),
        frame_slots_(frame_slots),
        byte_budget_(byte_budget),
        retirements_(SharedRetirements()),
        callback_runner_(base::ThreadPool::CreateSequencedTaskRunner(
            {base::MayBlock(), base::TaskPriority::USER_VISIBLE})) {}

  alloy_gpu_frame_mode_t GetGpuMode() const {
    return mode_.load(std::memory_order_acquire);
  }

  void RequestUnbind() {
    if (unbound_.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    CEF_POST_TASK(CEF_UIT,
                  base::BindOnce(&BindingCore::FinishOnUi,
                                 base::WrapRefCounted(this), "unbound"));
  }

  void BindOnUi() {
    CEF_REQUIRE_UIT();
    if (unbound_.load(std::memory_order_acquire) || finished_) {
      FinishOnUi("unbound");
      return;
    }
    if (!browser_ || !browser_->IsValid()) {
      FinishOnUi("browser-invalid");
      return;
    }
    auto host_base = CefBrowserHostBase::FromBrowser(browser_);
    auto host =
        host_base ? AlloyBrowserHostImpl::FromBaseChecked(host_base) : nullptr;
    if (!host || !host->IsWindowRenderingDisabled() ||
        alloy_guest_is_runtime()) {
      FinishOnUi("browser-unsupported");
      return;
    }
    host_ = host;

    std::string initial_reason;
    std::unique_ptr<alloy::gpu::GpuCopier> initial_copier;
    bool admitted = false;
    const auto* command = base::CommandLine::ForCurrentProcess();
    const std::string ozone =
        command ? command->GetSwitchValueASCII("ozone-platform") : "";
    const std::string configured_node =
        command ? command->GetSwitchValueASCII("alloy-headless-render-node")
                : "";
    auto* gpu_data = content::GpuDataManagerImpl::GetInstance();
    if (ozone != "headless") {
      initial_reason = "missing-ozone-platform-headless";
    } else if (!alloy::gpu::GpuAdapterPath(configured_node) ||
               configured_node != render_node_) {
      initial_reason = "headless-render-node-mismatch";
    } else if (!gpu_data || gpu_data->IsGpuCompositingDisabled()) {
      initial_reason = "gpu-compositing-disabled";
    } else {
      initial_copier = alloy::gpu::CreateNativeGpuCopier(render_node_);
      if (!initial_copier) {
        initial_reason = "native-gpu-copier-unavailable";
      } else {
        admitted = true;
      }
    }

    const auto service = content::GpuProcessHost::GetAlloyGuestService();
    session_ = std::make_unique<OsrFrameSession>(
        render_node_, admitted, std::move(initial_reason),
        ToRecoveryService(service), std::move(initial_copier),
        [](const std::string& node) {
          return alloy::gpu::CreateNativeGpuCopier(node);
        },
        [this](OsrGpuMode mode, const std::string& reason) {
          HandleModeChangedOnUi(mode, reason);
        },
        [this](bool enabled) { ScheduleSharedTextureOnUi(enabled); });

    if (!session_->Configure(frame_slots_, byte_budget_)) {
      FinishOnUi("invalid-budget");
      return;
    }

    mode_.store(ToPublicMode(session_->mode()), std::memory_order_release);
    prior_shared_texture_ = host_->GetAlloySharedTexture();
    interceptor_ = std::make_shared<Interceptor>(this);
    host_->SetAlloyOsrFrameInterceptor(interceptor_);
    host_->SetAlloyGpuCaptureFailure(base::BindRepeating(
        &BindingCore::OnVizCaptureStopped, base::WrapRefCounted(this)));
    crash_subscription_ = content::GpuProcessHost::AddAlloyGpuCrashCallback(
        base::BindRepeating(&BindingCore::OnGpuProcessCrashed,
                            base::WrapRefCounted(this)));

    if (admitted) {
      host_->SetAlloySharedTexture(true);
    } else {
      host_->SetAlloySharedTexture(false);
      session_->EmitInitialModeIfCpuOnly();
    }
  }

 private:
  friend class base::RefCountedThreadSafe<BindingCore>;

  class Interceptor final : public alloy::gpu_impl::AlloyOsrFrameInterceptor {
   public:
    explicit Interceptor(BindingCore* owner) : owner_(owner) {}

    bool OnPaint(cef_paint_element_type_t type,
                 const void* buffer,
                 int width,
                 int height) override {
      return owner_->OnPaint(type, buffer, width, height);
    }

    bool OnAcceleratedPaint(cef_paint_element_type_t type,
                            const CefAcceleratedPaintInfo& info) override {
      return owner_->OnAcceleratedPaint(type, info);
    }

    void OnBrowserClosing() override { owner_->OnBrowserClosing(); }

   private:
    const scoped_refptr<BindingCore> owner_;
  };

  ~BindingCore() = default;

  static bool SurfaceFromType(cef_paint_element_type_t type,
                              uint64_t* surface) {
    if (type == PET_VIEW) {
      *surface = 0;
      return true;
    }
    if (type == PET_POPUP) {
      *surface = 1;
      return true;
    }
    return false;
  }

  bool OnPaint(cef_paint_element_type_t type,
               const void* buffer,
               int width,
               int height) {
    CEF_REQUIRE_UIT();
    if (finished_ || !session_) {
      return false;
    }
    uint64_t surface = 0;
    if (!SurfaceFromType(type, &surface)) {
      return false;
    }
    const auto* timing = alloy::guest::media::ScopedSourceReference::Frame();
    const bool has_source_time = timing != nullptr;
    const int64_t source_time_us = timing ? timing->source_us : 0;
    auto capture = session_->OnCpuPaint(surface, width, height, buffer,
                                        has_source_time, source_time_us);
    if (!capture) {
      return true;
    }
    const uint64_t token = capture->ticket.token;
    CefRefPtr<AlloyOsrFrame> frame = new OsrFrameImpl(
        capture->meta, std::move(capture->pixels),
        [self = base::WrapRefCounted(this), token] {
          self->ReleaseSlot(token);
        });
    DeliverFrame(std::move(frame));
    return true;
  }

  bool OnAcceleratedPaint(cef_paint_element_type_t type,
                          const CefAcceleratedPaintInfo& info) {
    CEF_REQUIRE_UIT();
    if (finished_ || !session_) {
      return false;
    }
    uint64_t surface = 0;
    if (!SurfaceFromType(type, &surface)) {
      return false;
    }
    if (info.plane_count <= 0 || info.plane_count > 4) {
      HandleCaptureFailureOnUi("invalid-accelerated-planes");
      return true;
    }
    alloy::gpu::GpuSource source;
    source.width = info.extra.visible_rect.width;
    source.height = info.extra.visible_rect.height;
    source.x = info.extra.visible_rect.x;
    source.y = info.extra.visible_rect.y;
    source.coded_width = info.extra.coded_size.width;
    source.coded_height = info.extra.coded_size.height;
    source.modifier = info.modifier;
    if (info.format == CEF_COLOR_TYPE_BGRA_8888) {
      source.format = alloy::gpu::kGpuArgb8888;
    } else if (info.format == CEF_COLOR_TYPE_RGBA_8888) {
      source.format = alloy::gpu::kGpuAbgr8888;
    }
    for (int i = 0; i < info.plane_count; ++i) {
      source.handles.push_back(info.planes[i].fd);
      source.planes.push_back({info.planes[i].stride, info.planes[i].offset, 0});
    }
    const auto* timing = alloy::guest::media::ScopedSourceReference::Frame();
    const int64_t source_time_us = timing ? timing->source_us : 0;
    const auto service = content::GpuProcessHost::GetAlloyGuestService();
    auto capture = session_->OnGpuPaint(
        surface, source, source_time_us, ToRecoveryService(service),
        ToRecoveryBudget(service), base::TimeTicks::Now());
    if (!capture) {
      return true;
    }
    const uint64_t token = capture->ticket.token;
    auto gpu_buffer = alloy::gpu::MakeValidatedGpuBuffer(
        std::move(capture->allocation), retirements_,
        [self = base::WrapRefCounted(this), token] {
          self->ReleaseSlot(token);
        },
        alloy::gpu::IsSyncFile,
        [self = base::WrapRefCounted(this), token] {
          self->HandleLeaseFailed(token);
        });
    if (!gpu_buffer) {
      return true;
    }
    DeliverFrame(new OsrFrameImpl(capture->meta, std::move(gpu_buffer)));
    return true;
  }

  void ReleaseSlot(uint64_t token) {
    if (session_) {
      session_->pool().Release(token);
    }
  }

  void HandleLeaseFailed(uint64_t token) {
    if (!session_) {
      return;
    }
    bool current_copier = false;
    uint64_t failed_epoch = 0;
    session_->pool().FailLease(token, &current_copier, &failed_epoch);
    if (current_copier) {
      CEF_POST_TASK(CEF_UIT,
                    base::BindOnce(&BindingCore::HandleLeaseFailureOnUi,
                                   base::WrapRefCounted(this), failed_epoch));
    }
  }

  void HandleLeaseFailureOnUi(uint64_t failed_epoch) {
    CEF_REQUIRE_UIT();
    if (finished_ || !session_) {
      return;
    }
    const auto service = content::GpuProcessHost::GetAlloyGuestService();
    if (session_->HandleLeaseFailure(
            failed_epoch, ToRecoveryService(service), ToRecoveryBudget(service),
            base::TimeTicks::Now(), "gpu-release-fence-failed")) {
      UpdateRecoveryTimer();
    }
  }

  void OnVizCaptureStopped() {
    CEF_POST_TASK(CEF_UIT,
                  base::BindOnce(&BindingCore::HandleCaptureFailureOnUi,
                                 base::WrapRefCounted(this),
                                 "viz-capture-stopped"));
  }

  void OnGpuProcessCrashed(
      content::GpuProcessHost::AlloyGuestService failed,
      base::TimeTicks now) {
    CEF_REQUIRE_UIT();
    if (finished_ || !session_) {
      return;
    }
    session_->HandleGpuCrash(ToRecoveryService(failed),
                             ToRecoveryBudget(failed), now);
    UpdateRecoveryTimer();
  }

  void HandleCaptureFailureOnUi(const std::string& reason) {
    CEF_REQUIRE_UIT();
    if (finished_ || !session_) {
      return;
    }
    const auto service = content::GpuProcessHost::GetAlloyGuestService();
    session_->HandleCaptureFailure(ToRecoveryService(service),
                                   ToRecoveryBudget(service),
                                   base::TimeTicks::Now(), reason);
    UpdateRecoveryTimer();
  }

  void PollRecoveryOnUi() {
    CEF_REQUIRE_UIT();
    if (finished_ || !session_) {
      recovery_timer_.Stop();
      return;
    }
    const auto service = content::GpuProcessHost::GetAlloyGuestService();
    session_->PollRecovery(ToRecoveryService(service),
                           ToRecoveryBudget(service), base::TimeTicks::Now());
    UpdateRecoveryTimer();
  }

  void UpdateRecoveryTimer() {
    if (finished_ || !session_ || !session_->needs_recovery_poll()) {
      recovery_timer_.Stop();
      return;
    }
    if (!recovery_timer_.IsRunning()) {
      recovery_timer_.Start(
          FROM_HERE, kRecoveryPollInterval,
          base::BindRepeating(&BindingCore::PollRecoveryOnUi,
                              base::WrapRefCounted(this)));
    }
  }

  void ScheduleSharedTextureOnUi(bool enabled) {
    CEF_POST_TASK(CEF_UIT,
                  base::BindOnce(&BindingCore::ApplySharedTextureOnUi,
                                 base::WrapRefCounted(this), enabled));
  }

  void ApplySharedTextureOnUi(bool enabled) {
    CEF_REQUIRE_UIT();
    if (finished_ || !host_ || !session_) {
      return;
    }
    if (session_->wants_gpu() != enabled) {
      return;
    }
    host_->SetAlloySharedTexture(enabled);
  }

  void HandleModeChangedOnUi(OsrGpuMode mode, const std::string& reason) {
    const auto public_mode = ToPublicMode(mode);
    mode_.store(public_mode, std::memory_order_release);
    UpdateRecoveryTimer();
    if (finished_) {
      return;
    }
    callback_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](scoped_refptr<BindingCore> self, alloy_gpu_frame_mode_t next,
               std::string why) {
              if (self->handler_) {
                self->handler_->OnGpuModeChanged(next, why);
              }
            },
            base::WrapRefCounted(this), public_mode, reason));
  }

  void DeliverFrame(CefRefPtr<AlloyOsrFrame> frame) {
    callback_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](scoped_refptr<BindingCore> self,
               CefRefPtr<AlloyOsrFrame> delivered) {
              if (self->handler_) {
                self->handler_->OnFrame(std::move(delivered));
              }
            },
            base::WrapRefCounted(this), std::move(frame)));
  }

  void OnBrowserClosing() {
    CEF_REQUIRE_UIT();
    unbound_.store(true, std::memory_order_release);
    FinishOnUi("browser-closed");
  }

  void FinishOnUi(const std::string& reason) {
    CEF_REQUIRE_UIT();
    if (finished_) {
      return;
    }
    finished_ = true;
    recovery_timer_.Stop();
    crash_subscription_ = {};
    if (host_) {
      host_->SetAlloyGpuCaptureFailure({});
      host_->SetAlloyOsrFrameInterceptor({});
      if (reason != "browser-closed") {
        host_->SetAlloySharedTexture(prior_shared_texture_);
      }
      host_ = nullptr;
    }
    interceptor_.reset();
    if (session_) {
      session_->Retire();
    }
    browser_ = nullptr;
    Registry().Release(browser_id_);
    retirements_.reset();
    callback_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](scoped_refptr<BindingCore> self, std::string why) {
              CefRefPtr<AlloyOsrFrameHandler> handler =
                  std::move(self->handler_);
              if (handler) {
                handler->OnUnbound(why);
              }
            },
            base::WrapRefCounted(this), reason));
  }

  const int browser_id_;
  CefRefPtr<CefBrowser> browser_;
  CefRefPtr<AlloyBrowserHostImpl> host_;
  CefRefPtr<AlloyOsrFrameHandler> handler_;
  const std::string render_node_;
  const uint32_t frame_slots_;
  const uint64_t byte_budget_;
  std::shared_ptr<alloy::gpu::GpuRetirements> retirements_;
  const scoped_refptr<base::SequencedTaskRunner> callback_runner_;
  std::unique_ptr<OsrFrameSession> session_;
  std::shared_ptr<Interceptor> interceptor_;
  base::CallbackListSubscription crash_subscription_;
  base::RepeatingTimer recovery_timer_;
  std::atomic<alloy_gpu_frame_mode_t> mode_{ALLOY_GPU_FRAME_MODE_CPU_ONLY};
  std::atomic<bool> unbound_{false};
  bool finished_ = false;
  bool prior_shared_texture_ = false;
};

class BindingImpl final : public AlloyOsrFrameBinding {
 public:
  explicit BindingImpl(scoped_refptr<BindingCore> core)
      : core_(std::move(core)) {}

  void Unbind() override { core_->RequestUnbind(); }

  alloy_gpu_frame_mode_t GetGpuMode() override { return core_->GetGpuMode(); }

 private:
  const scoped_refptr<BindingCore> core_;
  IMPLEMENT_REFCOUNTING(BindingImpl);
};

}  // namespace

CefRefPtr<AlloyOsrFrameBinding> AlloyBindBrowserGpuFrames(
    CefRefPtr<CefBrowser> browser,
    CefRefPtr<AlloyOsrFrameHandler> handler,
    const CefString& render_node,
    uint32_t frame_slots,
    uint64_t byte_budget) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  if (!browser || !handler || !browser->IsValid() ||
      alloy_guest_is_runtime()) {
    return nullptr;
  }
  const std::string node = render_node.ToString();
  if (!alloy::gpu::GpuAdapterPath(node) ||
      !alloy::gpu::ValidateOsrBindingLimits(frame_slots, byte_budget)) {
    return nullptr;
  }
  auto host = browser->GetHost();
  if (!host || !host->IsWindowRenderingDisabled()) {
    return nullptr;
  }
  const int browser_id = browser->GetIdentifier();
  if (!Registry().Claim(browser_id)) {
    return nullptr;
  }
  auto core = base::MakeRefCounted<BindingCore>(
      browser_id, std::move(browser), std::move(handler), node, frame_slots,
      byte_budget);
  CEF_POST_TASK(CEF_UIT, base::BindOnce(&BindingCore::BindOnUi, core));
  return new BindingImpl(std::move(core));
}
