// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/gpu/gpu_types.h"

#include <array>
#include <climits>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <vector>

#include "brave/alloy/gpu/gpu_copy_drain.h"
#include "third_party/angle/include/EGL/egl.h"
#include "third_party/angle/include/EGL/eglext.h"
#include "third_party/angle/include/GLES3/gl3.h"
#include "third_party/angle/include/GLES2/gl2ext.h"
#include "third_party/minigbm/src/gbm.h"

namespace alloy::gpu {
namespace {

// Use the system native EGL/GBM implementation, not Chromium's ANGLE EGL
// symbols. Calls are resolved from the explicit native library and its own
// eglGetProcAddress; no GL implementation is changed in the browser process.
class Native final : public GpuCopier {
 public:
  ~Native() override {
    if (display_ != EGL_NO_DISPLAY) {
      if (context_ != EGL_NO_CONTEXT) {
        eglDestroyContext_(display_, context_);
      }
      eglTerminate_(display_);
    }
    if (device_) {
      gbm_device_destroy_(device_);
    }
    if (gbm_library_) {
      dlclose(gbm_library_);
    }
    if (egl_library_) {
      dlclose(egl_library_);
    }
  }

  bool Initialize(const std::string& path) {
    if (!GpuAdapterPath(path)) return false;
    fd_.reset(open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW));
    struct stat metadata = {};
    if (!fd_.is_valid() || fstat(fd_.get(), &metadata) ||
        !S_ISCHR(metadata.st_mode) || major(metadata.st_rdev) != 226 ||
        minor(metadata.st_rdev) < 128 || minor(metadata.st_rdev) > 255 ||
        path != "/dev/dri/renderD" + std::to_string(minor(metadata.st_rdev))) {
      return false;
    }
    adapter_ = metadata.st_rdev;
    egl_library_ = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    gbm_library_ = dlopen("libgbm.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!egl_library_ || !gbm_library_) return false;
#define LOAD_EGL(name)                                                   \
  name##_ = reinterpret_cast<decltype(name##_)>(dlsym(egl_library_, #name)); \
  if (!name##_) return false
    LOAD_EGL(eglGetProcAddress);
    LOAD_EGL(eglInitialize);
    LOAD_EGL(eglTerminate);
    LOAD_EGL(eglQueryString);
    LOAD_EGL(eglQueryAPI);
    LOAD_EGL(eglBindAPI);
    LOAD_EGL(eglCreateContext);
    LOAD_EGL(eglDestroyContext);
    LOAD_EGL(eglMakeCurrent);
    LOAD_EGL(eglGetCurrentDisplay);
    LOAD_EGL(eglGetCurrentContext);
    LOAD_EGL(eglGetCurrentSurface);
#undef LOAD_EGL
#define LOAD_GBM(name)                                                   \
  name##_ = reinterpret_cast<decltype(name##_)>(dlsym(gbm_library_, #name)); \
  if (!name##_) return false
    LOAD_GBM(gbm_create_device);
    LOAD_GBM(gbm_device_destroy);
    LOAD_GBM(gbm_bo_create_with_modifiers2);
    LOAD_GBM(gbm_bo_destroy);
    LOAD_GBM(gbm_bo_get_modifier);
    LOAD_GBM(gbm_bo_get_plane_count);
    LOAD_GBM(gbm_bo_get_fd_for_plane);
    LOAD_GBM(gbm_bo_get_stride_for_plane);
    LOAD_GBM(gbm_bo_get_offset);
#undef LOAD_GBM
#define LOAD_PROC(name)                                                      \
  name##_ = reinterpret_cast<decltype(name##_)>(eglGetProcAddress_(#name));  \
  if (!name##_) return false
    LOAD_PROC(eglGetPlatformDisplayEXT);
    LOAD_PROC(eglCreateImageKHR);
    LOAD_PROC(eglDestroyImageKHR);
    LOAD_PROC(eglQueryDmaBufModifiersEXT);
    LOAD_PROC(eglCreateSyncKHR);
    LOAD_PROC(eglDestroySyncKHR);
    LOAD_PROC(eglDupNativeFenceFDANDROID);
    LOAD_PROC(glGenTextures);
    LOAD_PROC(glDeleteTextures);
    LOAD_PROC(glBindTexture);
    LOAD_PROC(glTexParameteri);
    LOAD_PROC(glEGLImageTargetTexture2DOES);
    LOAD_PROC(glGenFramebuffers);
    LOAD_PROC(glDeleteFramebuffers);
    LOAD_PROC(glBindFramebuffer);
    LOAD_PROC(glFramebufferTexture2D);
    LOAD_PROC(glCheckFramebufferStatus);
    LOAD_PROC(glGetError);
    LOAD_PROC(glBlitFramebuffer);
    LOAD_PROC(glFinish);
    LOAD_PROC(glFlush);
    LOAD_PROC(glGetString);
#undef LOAD_PROC
    device_ = gbm_create_device_(fd_.get());
    if (!device_) return false;
    auto display =
        eglGetPlatformDisplayEXT_(EGL_PLATFORM_GBM_KHR, device_, nullptr);
    if (display == EGL_NO_DISPLAY ||
        !eglInitialize_(display, nullptr, nullptr)) {
      return false;
    }
    display_ = display;
    const char* extensions = eglQueryString_(display_, EGL_EXTENSIONS);
    if (!extensions) return false;
    const std::string list = " " + std::string(extensions) + " ";
    for (const char* extension : {"EGL_EXT_image_dma_buf_import",
                                  "EGL_EXT_image_dma_buf_import_modifiers",
                                  "EGL_ANDROID_native_fence_sync",
                                  "EGL_KHR_no_config_context",
                                  "EGL_KHR_surfaceless_context"}) {
      if (list.find(" " + std::string(extension) + " ") == std::string::npos) {
        return false;
      }
    }
    const EGLenum previous_api = eglQueryAPI_();
    if (!eglBindAPI_(EGL_OPENGL_ES_API)) {
      eglBindAPI_(previous_api);
      return false;
    }
    const EGLint attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    context_ =
        eglCreateContext_(display_, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attributes);
    eglBindAPI_(previous_api);
    if (context_ == EGL_NO_CONTEXT) return false;
    Current current(*this);
    if (!current.valid) return false;
    const auto* renderer = glGetString_(GL_RENDERER);
    if (!renderer ||
        strstr(reinterpret_cast<const char*>(renderer), "llvmpipe") ||
        strstr(reinterpret_cast<const char*>(renderer), "SwiftShader")) {
      return false;
    }
    // Cache renderable ARGB8888 modifiers once during Initialize() instead of
    // querying eglQueryDmaBufModifiersEXT on every frame.
    EGLint count = 0;
    if (!eglQueryDmaBufModifiersEXT_(display_, kGpuArgb8888, 0, nullptr, nullptr,
                                     &count) ||
        count <= 0) {
      return false;
    }
    std::vector<EGLuint64KHR> modifiers(count);
    std::vector<EGLBoolean> external(count);
    if (!eglQueryDmaBufModifiersEXT_(display_, kGpuArgb8888, count,
                                     modifiers.data(), external.data(),
                                     &count)) {
      return false;
    }
    renderable_modifiers_.clear();
    for (int i = 0; i < count; ++i) {
      if (!external[i]) {
        renderable_modifiers_.push_back(modifiers[i]);
      }
    }
    return !renderable_modifiers_.empty();
  }

  bool Probe() {
    constexpr int kSize = 16;
    const uint64_t linear[] = {0};  // DRM_FORMAT_MOD_LINEAR
    auto* bo = gbm_bo_create_with_modifiers2_(device_, kSize, kSize,
                                              kGpuArgb8888, linear, 1,
                                              GBM_BO_USE_RENDERING);
    if (!bo) return false;
    GpuAllocation result;
    bool copied = false;
    if (gbm_bo_get_plane_count_(bo) == 1) {
      base::ScopedFD fd(gbm_bo_get_fd_for_plane_(bo, 0));
      copied = Copy({kSize,
                     kSize,
                     kGpuArgb8888,
                     gbm_bo_get_modifier_(bo),
                     {fd.get()},
                     {{gbm_bo_get_stride_for_plane_(bo, 0),
                       gbm_bo_get_offset_(bo, 0), 0}}},
                    &result);
    }
    gbm_bo_destroy_(bo);
    return copied && ValidateGpuHandles(result);
  }

  bool Copy(const GpuSource& source, GpuAllocation* output) override {
    if (!output || !ValidateGpuSource(source) ||
        renderable_modifiers_.empty()) {
      return false;
    }
    Current current(*this);
    if (!current.valid) return false;
    // Current's destructor completes all source reads on every exit, before
    // restoring EGL state and returning the borrowed resource to CEF.
    Image from(*this);
    Image to(*this);
    if (!Import(source.coded_width ? source.coded_width : source.width,
                source.coded_height ? source.coded_height : source.height,
                source.format, source.modifier, source.planes, source.handles,
                &from)) {
      return false;
    }
    struct Buffer {
      Native& api;
      gbm_bo* value;
      ~Buffer() {
        if (value) api.gbm_bo_destroy_(value);
      }
    } buffer{*this, gbm_bo_create_with_modifiers2_(
                        device_, source.width, source.height, kGpuArgb8888,
                        renderable_modifiers_.data(),
                        renderable_modifiers_.size(), GBM_BO_USE_RENDERING)};
    if (!buffer.value) return false;
    GpuAllocation owned;
    owned.layout = {adapter_, kGpuArgb8888, gbm_bo_get_modifier_(buffer.value),
                    {}};
    const int planes = gbm_bo_get_plane_count_(buffer.value);
    if (planes <= 0 || planes > 4) return false;
    std::vector<int> handles;
    for (int i = 0; i < planes; ++i) {
      base::ScopedFD fd(gbm_bo_get_fd_for_plane_(buffer.value, i));
      const off_t size = fd.is_valid() ? lseek(fd.get(), 0, SEEK_END) : -1;
      if (size <= 0 || fcntl(fd.get(), F_SETFD, FD_CLOEXEC)) return false;
      owned.layout.planes.push_back({gbm_bo_get_stride_for_plane_(buffer.value, i),
                                     gbm_bo_get_offset_(buffer.value, i),
                                     static_cast<uint64_t>(size)});
      handles.push_back(fd.get());
      owned.planes.push_back(std::move(fd));
    }
    uint64_t bytes = 0;
    if (!GpuLayoutBytes(owned.layout, source.width, source.height, &bytes) ||
        !Import(source.width, source.height, kGpuArgb8888,
                owned.layout.modifier, owned.layout.planes, handles, &to)) {
      return false;
    }
    glBindFramebuffer_(GL_READ_FRAMEBUFFER, from.framebuffer);
    glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, to.framebuffer);
    glBlitFramebuffer_(source.x, source.y, source.x + source.width,
                       source.y + source.height, 0, 0, source.width,
                       source.height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    if (glGetError_() != GL_NO_ERROR) return false;
    const EGLint attributes[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID,
                                 EGL_NO_NATIVE_FENCE_FD_ANDROID, EGL_NONE};
    auto sync =
        eglCreateSyncKHR_(display_, EGL_SYNC_NATIVE_FENCE_ANDROID, attributes);
    if (sync == EGL_NO_SYNC_KHR) return false;
    glFlush_();
    owned.acquire.reset(eglDupNativeFenceFDANDROID_(display_, sync));
    eglDestroySyncKHR_(display_, sync);
    current.Drain();
    if (!owned.acquire.is_valid() || glGetError_() != GL_NO_ERROR ||
        fcntl(owned.acquire.get(), F_SETFD, FD_CLOEXEC)) {
      return false;
    }
    *output = std::move(owned);
    return true;
  }

 private:
  struct Current {
    explicit Current(Native& value)
        : api(value),
          display(api.eglGetCurrentDisplay_()),
          context(api.eglGetCurrentContext_()),
          draw(api.eglGetCurrentSurface_(EGL_DRAW)),
          read(api.eglGetCurrentSurface_(EGL_READ)),
          previous_api(api.eglQueryAPI_()),
          valid(api.eglBindAPI_(EGL_OPENGL_ES_API) &&
                api.eglMakeCurrent_(api.display_, EGL_NO_SURFACE,
                                    EGL_NO_SURFACE, api.context_)) {}
    void Drain() { drain.Drain(api.glFinish_); }
    ~Current() {
      if (valid) {
        Drain();
        api.eglMakeCurrent_(api.display_, EGL_NO_SURFACE, EGL_NO_SURFACE,
                            EGL_NO_CONTEXT);
      }
      api.eglBindAPI_(previous_api);
      if (display != EGL_NO_DISPLAY) {
        api.eglMakeCurrent_(display, draw, read, context);
      }
    }
    Native& api;
    EGLDisplay display;
    EGLContext context;
    EGLSurface draw;
    EGLSurface read;
    EGLenum previous_api;
    bool valid;
    GpuCopyDrain drain;
  };

  struct Image {
    explicit Image(Native& value) : api(value) {}
    ~Image() {
      if (framebuffer) api.glDeleteFramebuffers_(1, &framebuffer);
      if (texture) api.glDeleteTextures_(1, &texture);
      if (image != EGL_NO_IMAGE_KHR) api.eglDestroyImageKHR_(api.display_, image);
    }
    Native& api;
    EGLImageKHR image = EGL_NO_IMAGE_KHR;
    GLuint texture = 0;
    GLuint framebuffer = 0;
  };

  bool Import(int width, int height, uint32_t format, uint64_t modifier,
              const std::vector<GpuPlane>& planes,
              const std::vector<int>& handles, Image* result) {
    static constexpr EGLint fds[] = {
        EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT,
        EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE3_FD_EXT};
    static constexpr EGLint strides[] = {
        EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
        EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT};
    static constexpr EGLint offsets[] = {
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT,
        EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT};
    static constexpr EGLint lo[] = {
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
        EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT};
    static constexpr EGLint hi[] = {
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
        EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT};
    std::vector<EGLint> attributes{EGL_WIDTH, width, EGL_HEIGHT, height,
                                   EGL_LINUX_DRM_FOURCC_EXT,
                                   static_cast<EGLint>(format)};
    for (size_t i = 0; i < planes.size(); ++i) {
      attributes.insert(
          attributes.end(),
          {fds[i], handles[i], strides[i],
           static_cast<EGLint>(planes[i].stride), offsets[i],
           static_cast<EGLint>(planes[i].offset)});
      if (modifier != ((uint64_t{1} << 56) - 1)) {
        attributes.insert(attributes.end(),
                          {lo[i], static_cast<EGLint>(modifier & 0xffffffff),
                           hi[i], static_cast<EGLint>(modifier >> 32)});
      }
    }
    attributes.push_back(EGL_NONE);
    result->image = eglCreateImageKHR_(display_, EGL_NO_CONTEXT,
                                       EGL_LINUX_DMA_BUF_EXT, nullptr,
                                       attributes.data());
    if (result->image == EGL_NO_IMAGE_KHR) return false;
    glGenTextures_(1, &result->texture);
    glBindTexture_(GL_TEXTURE_2D, result->texture);
    glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glEGLImageTargetTexture2DOES_(GL_TEXTURE_2D, result->image);
    glGenFramebuffers_(1, &result->framebuffer);
    glBindFramebuffer_(GL_FRAMEBUFFER, result->framebuffer);
    glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                            result->texture, 0);
    return glGetError_() == GL_NO_ERROR &&
           glCheckFramebufferStatus_(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
  }

  base::ScopedFD fd_;
  uint64_t adapter_ = 0;
  std::vector<uint64_t> renderable_modifiers_;
  void* egl_library_ = nullptr;
  void* gbm_library_ = nullptr;
  gbm_device* device_ = nullptr;
  EGLDisplay display_ = EGL_NO_DISPLAY;
  EGLContext context_ = EGL_NO_CONTEXT;
#define EGL_MEMBER(name) decltype(&name) name##_ = nullptr
  EGL_MEMBER(eglGetProcAddress);
  EGL_MEMBER(eglInitialize);
  EGL_MEMBER(eglTerminate);
  EGL_MEMBER(eglQueryString);
  EGL_MEMBER(eglQueryAPI);
  EGL_MEMBER(eglBindAPI);
  EGL_MEMBER(eglCreateContext);
  EGL_MEMBER(eglDestroyContext);
  EGL_MEMBER(eglMakeCurrent);
  EGL_MEMBER(eglGetCurrentDisplay);
  EGL_MEMBER(eglGetCurrentContext);
  EGL_MEMBER(eglGetCurrentSurface);
  EGL_MEMBER(gbm_create_device);
  EGL_MEMBER(gbm_device_destroy);
  EGL_MEMBER(gbm_bo_create_with_modifiers2);
  EGL_MEMBER(gbm_bo_destroy);
  EGL_MEMBER(gbm_bo_get_modifier);
  EGL_MEMBER(gbm_bo_get_plane_count);
  EGL_MEMBER(gbm_bo_get_fd_for_plane);
  EGL_MEMBER(gbm_bo_get_stride_for_plane);
  EGL_MEMBER(gbm_bo_get_offset);
  EGL_MEMBER(glGenTextures);
  EGL_MEMBER(glDeleteTextures);
  EGL_MEMBER(glBindTexture);
  EGL_MEMBER(glTexParameteri);
  EGL_MEMBER(glGenFramebuffers);
  EGL_MEMBER(glDeleteFramebuffers);
  EGL_MEMBER(glBindFramebuffer);
  EGL_MEMBER(glFramebufferTexture2D);
  EGL_MEMBER(glCheckFramebufferStatus);
  EGL_MEMBER(glGetError);
  EGL_MEMBER(glBlitFramebuffer);
  EGL_MEMBER(glFinish);
  EGL_MEMBER(glFlush);
  EGL_MEMBER(glGetString);
#undef EGL_MEMBER
  PFNEGLGETPLATFORMDISPLAYEXTPROC eglGetPlatformDisplayEXT_ = nullptr;
  PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHR_ = nullptr;
  PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHR_ = nullptr;
  PFNEGLQUERYDMABUFMODIFIERSEXTPROC eglQueryDmaBufModifiersEXT_ = nullptr;
  PFNEGLCREATESYNCKHRPROC eglCreateSyncKHR_ = nullptr;
  PFNEGLDESTROYSYNCKHRPROC eglDestroySyncKHR_ = nullptr;
  PFNEGLDUPNATIVEFENCEFDANDROIDPROC eglDupNativeFenceFDANDROID_ = nullptr;
  PFNGLEGLIMAGETARGETTEXTURE2DOESPROC glEGLImageTargetTexture2DOES_ = nullptr;
};

}  // namespace

std::unique_ptr<GpuCopier> CreateNativeGpuCopier(const std::string& adapter) {
  auto result = std::make_unique<Native>();
  return result->Initialize(adapter) ? std::move(result) : nullptr;
}

bool ProbeNativeGpuCopier(const std::string& adapter) {
  Native copier;
  return copier.Initialize(adapter) && copier.Probe();
}

}  // namespace alloy::gpu
