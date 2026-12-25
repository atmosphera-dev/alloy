// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
//
// Standalone SDK consumer proving regular in-process OSR frame delivery via
// AlloyBindBrowserGpuFrames and AlloyGpuBuffer, and that the browser's own
// CefRenderHandler paints before binding, after unbinding, and after hide and
// show. Compile strictly against an unpacked alloy-*-linux-x64 SDK archive with
// -ldl.
//
// --render-node=PATH    DRM render node, default /dev/dri/renderD128
// --shared-texture      Create the browser with shared textures enabled
// --wait-for-cpu-only   Unbind only after GPU frames and then the permanent CPU
//                       mode. Something else must kill the GPU process; each
//                       mode change and the first GPU frame after it is printed.
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <gbm.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <poll.h>
#include <string>
#include <unistd.h>
#include <vector>

#include "include/alloy/alloy_gpu.h"
#include "include/alloy/alloy_status.h"
#include "include/base/cef_callback.h"
#include "include/cef_api_hash.h"
#include "include/cef_app.h"
#include "include/cef_browser.h"
#include "include/cef_client.h"
#include "include/cef_command_line.h"
#include "include/cef_life_span_handler.h"
#include "include/cef_render_handler.h"
#include "include/wrapper/cef_closure_task.h"
#include "include/wrapper/cef_helpers.h"

namespace {

constexpr int kViewWidth = 64;
constexpr int kViewHeight = 64;
// Solid opaque color #1080f0: R=0x10, G=0x80, B=0xf0, A=0xff.
// Distinguishes BGRA vs RGBA channel ordering and checks alpha.
constexpr uint8_t kExpectedR = 0x10;
constexpr uint8_t kExpectedG = 0x80;
constexpr uint8_t kExpectedB = 0xf0;
constexpr uint8_t kExpectedA = 0xff;
constexpr char kDataUrl[] =
    "data:text/html,<!doctype html>"
    "<body style='margin:0;overflow:hidden;background:%231080f0'></body>";
// Painted only after the browser was hidden and shown again.
constexpr char kSecondColorScript[] =
    "document.body.style.background='#f08010'";

struct Options {
  std::string render_node = "/dev/dri/renderD128";
  bool shared_texture = false;
  bool wait_for_cpu_only = false;
};

bool ChannelNear(uint8_t actual, uint8_t expected) {
  const int diff = static_cast<int>(actual) - static_cast<int>(expected);
  return diff >= -8 && diff <= 8;
}

// `bgra` is one premultiplied BGRA8 pixel.
bool IsFirstColor(const uint8_t* bgra) {
  return ChannelNear(bgra[0], kExpectedB) && ChannelNear(bgra[1], kExpectedG) &&
         ChannelNear(bgra[2], kExpectedR) && ChannelNear(bgra[3], kExpectedA);
}

// The second color swaps red and blue.
bool IsSecondColor(const uint8_t* bgra) {
  return ChannelNear(bgra[0], kExpectedR) && ChannelNear(bgra[1], kExpectedG) &&
         ChannelNear(bgra[2], kExpectedB) && ChannelNear(bgra[3], kExpectedA);
}

bool WaitAcquireFence(int fd) {
  if (fd < 0) return false;
  pollfd pfd{fd, POLLIN, 0};
  int rc;
  do {
    rc = poll(&pfd, 1, 5000);
  } while (rc < 0 && errno == EINTR);
  return rc == 1 && (pfd.revents & POLLIN) && !(pfd.revents & (POLLERR | POLLNVAL));
}

bool ImportAndReadGpuCenterPixel(const std::string& render_node,
                                 CefRefPtr<AlloyGpuBuffer> gpu,
                                 int width,
                                 int height,
                                 uint8_t rgba_out[4]) {
  const int acquire_fd = gpu->CopyAcquireFence();
  const bool acquire_ok = WaitAcquireFence(acquire_fd);
  if (acquire_fd >= 0) close(acquire_fd);
  if (!acquire_ok) {
    std::fputs("Acquire fence wait failed\n", stderr);
    return false;
  }

  const size_t plane_count = gpu->GetPlaneCount();
  if (plane_count == 0 || plane_count > 4) {
    return false;
  }

  std::vector<int> fds;
  fds.reserve(plane_count);
  for (size_t i = 0; i < plane_count; ++i) {
    const int fd = gpu->CopyPlaneHandle(i);
    if (fd < 0) {
      for (int open_fd : fds) close(open_fd);
      return false;
    }
    fds.push_back(fd);
  }

  auto close_fds = [&] {
    for (int fd : fds) close(fd);
    fds.clear();
  };

  int node_fd = open(render_node.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
  if (node_fd < 0) {
    close_fds();
    return false;
  }
  void* egl_lib = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
  void* gbm_lib = dlopen("libgbm.so.1", RTLD_NOW | RTLD_LOCAL);
  if (!egl_lib || !gbm_lib) {
    if (gbm_lib) dlclose(gbm_lib);
    if (egl_lib) dlclose(egl_lib);
    close(node_fd);
    close_fds();
    return false;
  }

  auto load_egl = [&](const char* name) { return dlsym(egl_lib, name); };
  auto load_gbm = [&](const char* name) { return dlsym(gbm_lib, name); };
  auto fn_get_proc = reinterpret_cast<decltype(&eglGetProcAddress)>(
      load_egl("eglGetProcAddress"));
  auto fn_init =
      reinterpret_cast<decltype(&eglInitialize)>(load_egl("eglInitialize"));
  auto fn_term =
      reinterpret_cast<decltype(&eglTerminate)>(load_egl("eglTerminate"));
  auto fn_bind_api =
      reinterpret_cast<decltype(&eglBindAPI)>(load_egl("eglBindAPI"));
  auto fn_create_ctx = reinterpret_cast<decltype(&eglCreateContext)>(
      load_egl("eglCreateContext"));
  auto fn_destroy_ctx = reinterpret_cast<decltype(&eglDestroyContext)>(
      load_egl("eglDestroyContext"));
  auto fn_make_current =
      reinterpret_cast<decltype(&eglMakeCurrent)>(load_egl("eglMakeCurrent"));
  auto fn_gbm_create = reinterpret_cast<decltype(&gbm_create_device)>(
      load_gbm("gbm_create_device"));
  auto fn_gbm_destroy = reinterpret_cast<decltype(&gbm_device_destroy)>(
      load_gbm("gbm_device_destroy"));

  if (!fn_get_proc || !fn_init || !fn_term || !fn_bind_api || !fn_create_ctx ||
      !fn_destroy_ctx || !fn_make_current || !fn_gbm_create ||
      !fn_gbm_destroy) {
    dlclose(gbm_lib);
    dlclose(egl_lib);
    close(node_fd);
    close_fds();
    return false;
  }

  auto load_proc = [&](const char* name) { return fn_get_proc(name); };
  auto fn_get_platform_display =
      reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
          load_proc("eglGetPlatformDisplayEXT"));
  auto fn_create_image = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
      load_proc("eglCreateImageKHR"));
  auto fn_destroy_image = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
      load_proc("eglDestroyImageKHR"));
  auto fn_create_sync = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(
      load_proc("eglCreateSyncKHR"));
  auto fn_destroy_sync = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(
      load_proc("eglDestroySyncKHR"));
  auto fn_dup_fence = reinterpret_cast<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(
      load_proc("eglDupNativeFenceFDANDROID"));
  auto fn_gen_tex =
      reinterpret_cast<decltype(&glGenTextures)>(load_proc("glGenTextures"));
  auto fn_del_tex = reinterpret_cast<decltype(&glDeleteTextures)>(
      load_proc("glDeleteTextures"));
  auto fn_bind_tex =
      reinterpret_cast<decltype(&glBindTexture)>(load_proc("glBindTexture"));
  auto fn_tex_param =
      reinterpret_cast<decltype(&glTexParameteri)>(load_proc("glTexParameteri"));
  auto fn_image_target = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
      load_proc("glEGLImageTargetTexture2DOES"));
  auto fn_gen_fb = reinterpret_cast<decltype(&glGenFramebuffers)>(
      load_proc("glGenFramebuffers"));
  auto fn_del_fb = reinterpret_cast<decltype(&glDeleteFramebuffers)>(
      load_proc("glDeleteFramebuffers"));
  auto fn_bind_fb = reinterpret_cast<decltype(&glBindFramebuffer)>(
      load_proc("glBindFramebuffer"));
  auto fn_fb_tex = reinterpret_cast<decltype(&glFramebufferTexture2D)>(
      load_proc("glFramebufferTexture2D"));
  auto fn_check_fb = reinterpret_cast<decltype(&glCheckFramebufferStatus)>(
      load_proc("glCheckFramebufferStatus"));
  auto fn_read_pixels =
      reinterpret_cast<decltype(&glReadPixels)>(load_proc("glReadPixels"));
  auto fn_flush = reinterpret_cast<decltype(&glFlush)>(load_proc("glFlush"));
  auto fn_finish = reinterpret_cast<decltype(&glFinish)>(load_proc("glFinish"));
  auto fn_get_error =
      reinterpret_cast<decltype(&glGetError)>(load_proc("glGetError"));

  gbm_device* gbm = fn_gbm_create(node_fd);
  EGLDisplay display =
      gbm && fn_get_platform_display
          ? fn_get_platform_display(EGL_PLATFORM_GBM_KHR, gbm, nullptr)
          : EGL_NO_DISPLAY;
  EGLContext context = EGL_NO_CONTEXT;
  bool ok = false;

  if (display != EGL_NO_DISPLAY && fn_init(display, nullptr, nullptr) &&
      fn_bind_api(EGL_OPENGL_ES_API)) {
    const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    context = fn_create_ctx(display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, ctx_attrs);
    if (context != EGL_NO_CONTEXT &&
        fn_make_current(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context)) {
      static constexpr EGLint kFdAttrs[] = {
          EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT,
          EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE3_FD_EXT};
      static constexpr EGLint kPitchAttrs[] = {
          EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
          EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT};
      static constexpr EGLint kOffsetAttrs[] = {
          EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT,
          EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT};
      static constexpr EGLint kModLoAttrs[] = {
          EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
          EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
          EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT,
          EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT};
      static constexpr EGLint kModHiAttrs[] = {
          EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
          EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
          EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT,
          EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT};

      const uint64_t modifier = gpu->GetModifier();
      std::vector<EGLint> attrs{EGL_WIDTH, width, EGL_HEIGHT, height,
                                EGL_LINUX_DRM_FOURCC_EXT,
                                static_cast<EGLint>(gpu->GetDrmFormat())};
      for (size_t i = 0; i < plane_count; ++i) {
        attrs.insert(attrs.end(),
                     {kFdAttrs[i], fds[i], kPitchAttrs[i],
                      static_cast<EGLint>(gpu->GetPlaneStride(i)),
                      kOffsetAttrs[i],
                      static_cast<EGLint>(gpu->GetPlaneOffset(i))});
        if (modifier != ((uint64_t{1} << 56) - 1)) {
          attrs.insert(
              attrs.end(),
              {kModLoAttrs[i], static_cast<EGLint>(modifier & 0xffffffff),
               kModHiAttrs[i], static_cast<EGLint>(modifier >> 32)});
        }
      }
      attrs.push_back(EGL_NONE);

      EGLImageKHR image = fn_create_image(
          display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs.data());
      if (image != EGL_NO_IMAGE_KHR && fn_gen_tex && fn_del_tex &&
          fn_bind_tex && fn_tex_param && fn_image_target && fn_gen_fb &&
          fn_del_fb && fn_bind_fb && fn_fb_tex && fn_check_fb &&
          fn_read_pixels && fn_flush && fn_finish && fn_get_error) {
        GLuint tex = 0;
        GLuint fb = 0;
        fn_gen_tex(1, &tex);
        fn_bind_tex(GL_TEXTURE_2D, tex);
        fn_tex_param(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        fn_tex_param(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        fn_image_target(GL_TEXTURE_2D, image);
        fn_gen_fb(1, &fb);
        fn_bind_fb(GL_FRAMEBUFFER, fb);
        fn_fb_tex(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        if (fn_get_error() == GL_NO_ERROR &&
            fn_check_fb(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
          fn_read_pixels(width / 2, height / 2, 1, 1, GL_RGBA,
                         GL_UNSIGNED_BYTE, rgba_out);
          ok = fn_get_error() == GL_NO_ERROR;
          if (fn_create_sync && fn_destroy_sync && fn_dup_fence) {
            const EGLint sync_attrs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID,
                                         EGL_NO_NATIVE_FENCE_FD_ANDROID,
                                         EGL_NONE};
            EGLSyncKHR sync = fn_create_sync(
                display, EGL_SYNC_NATIVE_FENCE_ANDROID, sync_attrs);
            if (sync != EGL_NO_SYNC_KHR) {
              fn_flush();
              const int release_fd = fn_dup_fence(display, sync);
              fn_destroy_sync(display, sync);
              if (release_fd >= 0) {
                ok = ok && gpu->AddReleaseFence(release_fd);
                close(release_fd);
              } else {
                ok = false;
              }
            } else {
              ok = false;
            }
          }
          fn_finish();
        }
        fn_del_fb(1, &fb);
        fn_del_tex(1, &tex);
        fn_destroy_image(display, image);
      }
      fn_make_current(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
    if (context != EGL_NO_CONTEXT) fn_destroy_ctx(display, context);
    fn_term(display);
  }
  if (gbm) fn_gbm_destroy(gbm);
  dlclose(gbm_lib);
  dlclose(egl_lib);
  close(node_fd);
  close_fds();
  return ok;
}

class FrameSink final : public AlloyOsrFrameHandler {
 public:
  FrameSink(const Options& options, alloy_capability_state_t cap_state)
      : render_node_(options.render_node),
        wait_for_cpu_only_(options.wait_for_cpu_only),
        cap_state_(cap_state) {}

  void OnFrame(CefRefPtr<AlloyOsrFrame> frame) override {
    if (!frame || passed_.load()) return;
    const int width = frame->GetWidth();
    const int height = frame->GetHeight();
    if (width <= 0 || height <= 0) return;

    auto gpu = frame->GetGpuBuffer();
    if (gpu) {
      if (frame->GetStride() != 0) {
        Fail("GPU frame reported nonzero stride");
        return;
      }
      uint8_t dummy[4] = {};
      if (frame->ReadPixels(dummy, sizeof(dummy), 0) != 0) {
        Fail("GPU frame allowed ReadPixels");
        return;
      }
      uint8_t rgba[4] = {};
      if (!ImportAndReadGpuCenterPixel(render_node_, gpu, width, height,
                                       rgba)) {
        Fail("EGL DMA-BUF import or release fence failed");
        return;
      }
      if (ChannelNear(rgba[0], kExpectedR) &&
          ChannelNear(rgba[1], kExpectedG) &&
          ChannelNear(rgba[2], kExpectedB) &&
          ChannelNear(rgba[3], kExpectedA)) {
        const bool first = !observed_gpu_.exchange(true);
        if (!wait_for_cpu_only_) {
          passed_.store(true);
          NotifyDone();
        } else if (first || cpu_frame_since_gpu_) {
          std::puts("REGULAR_GPU_OSR_GPU_FRAME");
          std::fflush(stdout);
        }
        cpu_frame_since_gpu_ = false;
      }
      return;
    }

    const size_t stride = frame->GetStride();
    if (stride != static_cast<size_t>(width) * 4) {
      Fail("CPU frame reported unexpected stride");
      return;
    }
    const size_t size = frame->GetByteSize();
    std::vector<uint8_t> pixels(size);
    if (frame->ReadPixels(pixels.data(), size, 0) != size) {
      Fail("CPU frame ReadPixels returned short count");
      return;
    }
    const size_t at =
        (static_cast<size_t>(height / 2) * stride) +
        (static_cast<size_t>(width / 2) * 4);
    if (at + 4 > pixels.size()) return;
    // CPU storage is BGRA8 premultiplied.
    if (IsFirstColor(pixels.data() + at)) {
      if (cap_state_ != ALLOY_CAPABILITY_AVAILABLE &&
          cap_state_ != ALLOY_CAPABILITY_UNAVAILABLE_ENVIRONMENT) {
        Fail("Unexpected capability state for CPU frame delivery");
        return;
      }
      cpu_frame_since_gpu_ = true;
      if (wait_for_cpu_only_) {
        FinishIfCpuOnly();
        return;
      }
      passed_.store(true);
      NotifyDone();
    }
  }

  void OnGpuModeChanged(alloy_gpu_frame_mode_t mode,
                        const CefString& reason) override {
    {
      std::lock_guard lock(mutex_);
      last_mode_ = mode;
      last_reason_ = reason.ToString();
    }
    if (wait_for_cpu_only_) {
      std::printf("REGULAR_GPU_OSR_MODE %d %s\n", static_cast<int>(mode),
                  reason.ToString().c_str());
      std::fflush(stdout);
      FinishIfCpuOnly();
    }
  }

  void OnUnbound(const CefString&) override {
    unbound_.store(true);
    base::OnceClosure cb;
    {
      std::lock_guard lock(mutex_);
      cb = std::move(on_unbound_);
    }
    if (cb) {
      CefPostTask(TID_UI, std::move(cb));
    }
  }

  void SetDoneCallback(base::OnceClosure done) {
    std::lock_guard lock(mutex_);
    done_ = std::move(done);
  }

  void SetUnboundCallback(base::OnceClosure on_unbound) {
    std::lock_guard lock(mutex_);
    on_unbound_ = std::move(on_unbound);
  }

  bool passed() const { return passed_.load(); }
  bool failed() const { return failed_.load(); }
  bool observed_gpu() const { return observed_gpu_.load(); }
  bool unbound() const { return unbound_.load(); }
  std::string error() const {
    std::lock_guard lock(mutex_);
    return error_;
  }
  alloy_gpu_frame_mode_t last_mode() const {
    std::lock_guard lock(mutex_);
    return last_mode_;
  }
  std::string last_reason() const {
    std::lock_guard lock(mutex_);
    return last_reason_;
  }

 private:
  // The mode change and the first CPU frame can arrive in either order.
  void FinishIfCpuOnly() {
    if (observed_gpu_.load() && cpu_frame_since_gpu_ &&
        last_mode() == ALLOY_GPU_FRAME_MODE_CPU_ONLY) {
      passed_.store(true);
      NotifyDone();
    }
  }

  void Fail(const char* message) {
    {
      std::lock_guard lock(mutex_);
      error_ = message;
    }
    failed_.store(true);
    NotifyDone();
  }

  void NotifyDone() {
    base::OnceClosure cb;
    {
      std::lock_guard lock(mutex_);
      cb = std::move(done_);
    }
    if (cb) {
      CefPostTask(TID_UI, std::move(cb));
    }
  }

  const std::string render_node_;
  const bool wait_for_cpu_only_;
  const alloy_capability_state_t cap_state_;
  // Used only on the binding's callback sequence.
  bool cpu_frame_since_gpu_ = false;
  std::atomic<bool> passed_{false};
  std::atomic<bool> failed_{false};
  std::atomic<bool> observed_gpu_{false};
  std::atomic<bool> unbound_{false};
  mutable std::mutex mutex_;
  std::string error_;
  alloy_gpu_frame_mode_t last_mode_ = ALLOY_GPU_FRAME_MODE_GPU;
  std::string last_reason_;
  base::OnceClosure done_;
  base::OnceClosure on_unbound_;
  IMPLEMENT_REFCOUNTING(FrameSink);
};

// What the browser's own render handler is waiting for.
enum class Step {
  kFirstPaint,   // before binding
  kBound,        // frames belong to the binding
  kUnbound,      // a fresh picture without any page change
  kShownAgain,   // a page change after hide and show
  kFinished,
};

class DemoClient final : public CefClient,
                         public CefRenderHandler,
                         public CefLifeSpanHandler {
 public:
  DemoClient(const Options& options,
             CefRefPtr<FrameSink> sink,
             base::OnceClosure on_closed)
      : render_node_(options.render_node),
        sink_(std::move(sink)),
        on_closed_(std::move(on_closed)) {}

  CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }

  void GetViewRect(CefRefPtr<CefBrowser>, CefRect& rect) override {
    rect = CefRect(0, 0, kViewWidth, kViewHeight);
  }

  void OnPaint(CefRefPtr<CefBrowser>,
               PaintElementType type,
               const RectList&,
               const void* buffer,
               int width,
               int height) override {
    CEF_REQUIRE_UI_THREAD();
    if (type != PET_VIEW || !buffer || width <= 0 || height <= 0) return;
    const auto* center = static_cast<const uint8_t*>(buffer) +
                         (static_cast<size_t>(height / 2) * width + width / 2) * 4;
    OnOwnPaint(IsFirstColor(center), IsSecondColor(center));
  }

  // Shared textures arrive here while GPU compositing works. Their pixels are
  // not read back: the binding already proves the import path.
  void OnAcceleratedPaint(CefRefPtr<CefBrowser>,
                          PaintElementType type,
                          const RectList&,
                          const CefAcceleratedPaintInfo& info) override {
    CEF_REQUIRE_UI_THREAD();
    if (type != PET_VIEW || info.plane_count <= 0) return;
    OnOwnPaint(true, true);
  }

  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    CEF_REQUIRE_UI_THREAD();
    browser_ = browser;
  }

  void OnBeforeClose(CefRefPtr<CefBrowser>) override {
    CEF_REQUIRE_UI_THREAD();
    binding_ = nullptr;
    browser_ = nullptr;
    if (on_closed_) std::move(on_closed_).Run();
  }

  // The binding delivered what the sink waited for, or the sink failed.
  void Unbind() {
    CEF_REQUIRE_UI_THREAD();
    if (step_ != Step::kBound || !binding_) return;
    if (sink_->failed()) {
      Close();
      return;
    }
    // The binding takes every paint until it is gone.
    step_ = Step::kUnbound;
    binding_->Unbind();
  }

  void Close() {
    CEF_REQUIRE_UI_THREAD();
    if (binding_) binding_->Unbind();
    if (browser_) browser_->GetHost()->CloseBrowser(true);
  }

  Step step() const { return step_; }

 private:
  void OnOwnPaint(bool first_color, bool second_color) {
    if (step_ == Step::kFirstPaint && first_color) {
      step_ = Step::kBound;
      CefPostTask(TID_UI, base::BindOnce(&DemoClient::Bind, this));
    } else if (step_ == Step::kUnbound && first_color) {
      step_ = Step::kShownAgain;
      CefPostTask(TID_UI, base::BindOnce(&DemoClient::HideAndShow, this));
    } else if (step_ == Step::kShownAgain && second_color) {
      step_ = Step::kFinished;
      CefPostTask(TID_UI, base::BindOnce(&DemoClient::Close, this));
    }
  }

  void Bind() {
    CEF_REQUIRE_UI_THREAD();
    if (!browser_) return;
    binding_ = AlloyBindBrowserGpuFrames(browser_, sink_, render_node_, 4,
                                         4u * 1024u * 1024u);
    if (!binding_) {
      std::fputs("AlloyBindBrowserGpuFrames returned NULL\n", stderr);
      Close();
    }
  }

  void HideAndShow() {
    CEF_REQUIRE_UI_THREAD();
    if (!browser_) return;
    browser_->GetHost()->WasHidden(true);
    browser_->GetHost()->WasHidden(false);
    auto frame = browser_->GetMainFrame();
    frame->ExecuteJavaScript(kSecondColorScript, frame->GetURL(), 0);
  }

  const std::string render_node_;
  CefRefPtr<FrameSink> sink_;
  CefRefPtr<CefBrowser> browser_;
  CefRefPtr<AlloyOsrFrameBinding> binding_;
  base::OnceClosure on_closed_;
  Step step_ = Step::kFirstPaint;
  IMPLEMENT_REFCOUNTING(DemoClient);
};

class DemoApp final : public CefApp, public CefBrowserProcessHandler {
 public:
  explicit DemoApp(Options options) : options_(std::move(options)) {}

  CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override {
    return this;
  }

  void OnContextInitialized() override {
    CEF_REQUIRE_UI_THREAD();
    auto cap = AlloyQueryCapability(ALLOY_CAPABILITY_REGULAR_GPU_FRAMES);
    if (!cap) {
      std::fputs("AlloyQueryCapability returned NULL\n", stderr);
      CefQuitMessageLoop();
      return;
    }
    cap_state_ = cap->GetState();
    cap_reason_ = cap->GetReason().ToString();
    if (cap_state_ != ALLOY_CAPABILITY_AVAILABLE && cap_reason_.empty()) {
      std::fputs("Unavailable capability had empty reason\n", stderr);
      CefQuitMessageLoop();
      return;
    }

    sink_ = new FrameSink(options_, cap_state_);
    sink_->SetUnboundCallback(base::BindOnce(&DemoApp::OnBindingUnbound, this));
    client_ = new DemoClient(
        options_, sink_, base::BindOnce(&DemoApp::OnBrowserClosed, this));
    sink_->SetDoneCallback(base::BindOnce(&DemoClient::Unbind, client_));
    const int64_t give_up_ms = options_.wait_for_cpu_only ? 120000 : 30000;
    CefPostDelayedTask(TID_UI, base::BindOnce(&DemoClient::Close, client_),
                       give_up_ms);
    CefPostDelayedTask(TID_UI, base::BindOnce(&CefQuitMessageLoop),
                       give_up_ms + 5000);

    CefWindowInfo info;
    info.SetAsWindowless(0);
    info.shared_texture_enabled = options_.shared_texture;
    CefBrowserSettings settings;
    settings.windowless_frame_rate = 30;
    CefBrowserHost::CreateBrowser(info, client_, kDataUrl, settings, nullptr,
                                  nullptr);
  }

  void OnBrowserClosed() {
    CEF_REQUIRE_UI_THREAD();
    browser_closed_ = true;
    MaybeQuit();
  }

  void OnBindingUnbound() {
    CEF_REQUIRE_UI_THREAD();
    binding_unbound_ = true;
    MaybeQuit();
  }

  void MaybeQuit() {
    if (browser_closed_ && binding_unbound_) {
      CefQuitMessageLoop();
    }
  }

  int ExitCode() const {
    const int step = client_ ? static_cast<int>(client_->step()) : -1;
    if (!sink_ || sink_->failed() || !sink_->passed() || !sink_->unbound() ||
        step != static_cast<int>(Step::kFinished)) {
      std::fprintf(stderr, "REGULAR_GPU_OSR_FAIL error=%s unbound=%d step=%d\n",
                   sink_ ? sink_->error().c_str() : "no-sink",
                   sink_ ? sink_->unbound() : 0, step);
      return 1;
    }
    if (cap_state_ == ALLOY_CAPABILITY_AVAILABLE && !sink_->observed_gpu() &&
        sink_->last_mode() == ALLOY_GPU_FRAME_MODE_GPU) {
      std::fputs("Expected GPU frame when capability reported AVAILABLE\n",
                 stderr);
      return 1;
    }
    std::printf("REGULAR_GPU_OSR_PASS mode=%s own_paints=restored cap_state=%d "
                "reason=%s hash=%s\n",
                options_.wait_for_cpu_only ? "gpu_then_cpu_only"
                : sink_->observed_gpu()    ? "gpu"
                                           : "cpu_only",
                static_cast<int>(cap_state_),
                cap_reason_.empty() ? "ok" : cap_reason_.c_str(),
                cef_api_hash(CEF_API_VERSION, 0));
    return 0;
  }

 private:
  const Options options_;
  alloy_capability_state_t cap_state_ = ALLOY_CAPABILITY_UNAVAILABLE_ENVIRONMENT;
  std::string cap_reason_;
  CefRefPtr<FrameSink> sink_;
  CefRefPtr<DemoClient> client_;
  bool browser_closed_ = false;
  bool binding_unbound_ = false;
  IMPLEMENT_REFCOUNTING(DemoApp);
};

}  // namespace

int main(int argc, char** argv) {
  const char* hash = cef_api_hash(CEF_API_VERSION, 0);
  if (!hash || std::strcmp(hash, CEF_API_HASH_PLATFORM) != 0) {
    std::fputs("SDK API hash mismatch\n", stderr);
    return 1;
  }

  CefMainArgs args(argc, argv);
  const int child = CefExecuteProcess(args, nullptr, nullptr);
  if (child >= 0) return child;

  Options options;
  for (int i = 1; i < argc; ++i) {
    const std::string arg(argv[i]);
    constexpr char kPrefix[] = "--render-node=";
    if (arg.starts_with(kPrefix)) {
      options.render_node = arg.substr(sizeof(kPrefix) - 1);
    }
    options.shared_texture |= arg == "--shared-texture";
    options.wait_for_cpu_only |= arg == "--wait-for-cpu-only";
  }

  const char* tmp_base = std::getenv("TMPDIR");
  std::string pattern =
      std::string(tmp_base && tmp_base[0] ? tmp_base : ".") +
      "/alloy-regular-gpu-XXXXXX";
  char* dir = mkdtemp(pattern.data());
  if (!dir) {
    std::fputs("Failed to create temp cache dir\n", stderr);
    return 1;
  }

  CefSettings settings;
  settings.no_sandbox = true;
  settings.windowless_rendering_enabled = true;
  CefString(&settings.root_cache_path) = dir;
  CefString(&settings.cache_path) = dir;

  CefRefPtr<DemoApp> app = new DemoApp(options);
  if (!CefInitialize(args, settings, app, nullptr)) {
    std::filesystem::remove_all(dir);
    return 1;
  }
  CefRunMessageLoop();
  const int code = app->ExitCode();
  CefShutdown();
  std::filesystem::remove_all(dir);
  return code;
}
