// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/reference_picture.h"
#include <cerrno>
#include <climits>
#include <dlfcn.h>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#include "third_party/khronos/EGL/egl.h"
#include "third_party/khronos/EGL/eglext.h"
#include "third_party/khronos/GLES3/gl3.h"
#include "third_party/khronos/GLES2/gl2ext.h"
#include "third_party/minigbm/src/gbm.h"
namespace alloy::reference {
class GpuReader::State {
 public:
  explicit State(std::string node) : node_(std::move(node)) {}
  ~State() {
    if (display_ != EGL_NO_DISPLAY) {
      if (context_ != EGL_NO_CONTEXT) eglDestroyContext_(display_, context_);
      eglTerminate_(display_);
    }
    if (device_) gbm_device_destroy_(device_);
    if (fd_ >= 0) close(fd_);
    if (gbm_) dlclose(gbm_);
    if (egl_) dlclose(egl_);
  }
  bool Initialize() {
    // Resolve the native implementation explicitly; libcef also exports EGL.
    egl_ = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    gbm_ = dlopen("libgbm.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!egl_ || !gbm_) return false;
#define LOAD(lib, name) name##_ = reinterpret_cast<decltype(name##_)>(dlsym(lib, #name)); if (!name##_) return false
    LOAD(egl_, eglGetProcAddress); LOAD(egl_, eglInitialize); LOAD(egl_, eglTerminate);
    LOAD(egl_, eglBindAPI); LOAD(egl_, eglCreateContext); LOAD(egl_, eglDestroyContext);
    LOAD(egl_, eglMakeCurrent); LOAD(egl_, eglQueryString);
    LOAD(gbm_, gbm_create_device); LOAD(gbm_, gbm_device_destroy);
#undef LOAD
#define PROC(name) name##_ = reinterpret_cast<decltype(name##_)>(eglGetProcAddress_(#name)); if (!name##_) return false
    PROC(eglGetPlatformDisplayEXT); PROC(eglCreateImageKHR); PROC(eglDestroyImageKHR);
    PROC(eglCreateSyncKHR); PROC(eglDestroySyncKHR); PROC(eglDupNativeFenceFDANDROID);
    PROC(glGenTextures); PROC(glDeleteTextures); PROC(glBindTexture); PROC(glTexParameteri);
    PROC(glEGLImageTargetTexture2DOES); PROC(glGenFramebuffers); PROC(glDeleteFramebuffers);
    PROC(glBindFramebuffer); PROC(glFramebufferTexture2D); PROC(glCheckFramebufferStatus);
    PROC(glGetError); PROC(glReadPixels); PROC(glFinish); PROC(glFlush); PROC(glGetString);
#undef PROC
    fd_ = open(node_.c_str(), O_RDWR | O_CLOEXEC);
    struct stat metadata = {};
    if (fd_ < 0 || fstat(fd_, &metadata) || !S_ISCHR(metadata.st_mode)) return false;
    adapter_ = metadata.st_rdev;
    device_ = gbm_create_device_(fd_);
    if (!device_) return false;
    display_ = eglGetPlatformDisplayEXT_(EGL_PLATFORM_GBM_KHR, device_, nullptr);
    if (display_ == EGL_NO_DISPLAY || !eglInitialize_(display_, nullptr, nullptr)) {
      display_ = EGL_NO_DISPLAY; return false;
    }
    const char* extensions = eglQueryString_(display_, EGL_EXTENSIONS);
    if (!extensions) return false;
    const std::string list = " " + std::string(extensions) + " ";
    for (const char* name : {"EGL_EXT_image_dma_buf_import", "EGL_EXT_image_dma_buf_import_modifiers",
         "EGL_ANDROID_native_fence_sync", "EGL_KHR_no_config_context", "EGL_KHR_surfaceless_context"})
      if (list.find(" " + std::string(name) + " ") == std::string::npos) return false;
    if (!eglBindAPI_(EGL_OPENGL_ES_API)) return false;
    const EGLint attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    context_ = eglCreateContext_(display_, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attributes);
    return context_ != EGL_NO_CONTEXT;
  }
  std::shared_ptr<const std::vector<uint8_t>> Read(CefRefPtr<AlloyGuestFrame> frame) {
    std::lock_guard lock(mutex_);
    if (!attempted_) { attempted_ = true; ready_ = Initialize(); }
    auto buffer = frame->GetGpuBuffer();
    if (!ready_ || !buffer || buffer->GetAdapterDevice() != adapter_ ||
        frame->GetWidth() <= 0 || frame->GetHeight() <= 0 ||
        buffer->GetDrmFormat() != 0x34325241 || !buffer->GetPlaneCount() || buffer->GetPlaneCount() > 4)
      return nullptr;
    if (!eglBindAPI_(EGL_OPENGL_ES_API) ||
        !eglMakeCurrent_(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, context_)) return nullptr;
    struct Current {
      State& api;
      ~Current() {
        api.glFinish_();
        api.eglMakeCurrent_(api.display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
      }
    } current{*this};
    const auto* renderer = glGetString_(GL_RENDERER);
    if (!renderer || strstr(reinterpret_cast<const char*>(renderer), "llvmpipe") ||
        strstr(reinterpret_cast<const char*>(renderer), "SwiftShader")) return nullptr;
    struct Handles {
      std::vector<int> fds;
      ~Handles() { for (int fd : fds) if (fd >= 0) close(fd); }
    } handles;
    const int acquire = buffer->CopyAcquireFence(); handles.fds.push_back(acquire);
    pollfd fence{acquire, POLLIN, 0};
    int observed;
    do { observed = poll(&fence, 1, 1000); } while (observed < 0 && errno == EINTR);
    if (acquire < 0 || observed != 1 || !(fence.revents & POLLIN)) return nullptr;
    static constexpr EGLint fds[] = {EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE3_FD_EXT};
    static constexpr EGLint strides[] = {EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT, EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT};
    static constexpr EGLint offsets[] = {EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT};
    static constexpr EGLint lo[] = {EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT};
    static constexpr EGLint hi[] = {EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT};
    std::vector<EGLint> attributes{EGL_WIDTH, frame->GetWidth(), EGL_HEIGHT, frame->GetHeight(),
        EGL_LINUX_DRM_FOURCC_EXT, static_cast<EGLint>(buffer->GetDrmFormat())};
    for (size_t i = 0; i < buffer->GetPlaneCount(); ++i) {
      int fd = buffer->CopyPlaneHandle(i); handles.fds.push_back(fd);
      auto stride = buffer->GetPlaneStride(i); auto offset = buffer->GetPlaneOffset(i);
      if (fd < 0 || !stride || stride > INT_MAX || offset > INT_MAX) return nullptr;
      attributes.insert(attributes.end(), {fds[i], fd, strides[i], static_cast<EGLint>(stride), offsets[i], static_cast<EGLint>(offset)});
      const auto modifier = buffer->GetModifier();
      if (modifier != ((uint64_t{1} << 56) - 1))
        attributes.insert(attributes.end(), {lo[i], static_cast<EGLint>(modifier & 0xffffffff), hi[i], static_cast<EGLint>(modifier >> 32)});
    }
    attributes.push_back(EGL_NONE);
    struct Image {
      State& api; EGLImageKHR value = EGL_NO_IMAGE_KHR; GLuint texture = 0, framebuffer = 0;
      ~Image() {
        // Complete queued reads on all error paths before releasing the lease.
        api.glFinish_();
        if (framebuffer) api.glDeleteFramebuffers_(1, &framebuffer);
        if (texture) api.glDeleteTextures_(1, &texture);
        if (value != EGL_NO_IMAGE_KHR) api.eglDestroyImageKHR_(api.display_, value);
      }
    } image{*this};
    image.value = eglCreateImageKHR_(display_, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes.data());
    if (image.value == EGL_NO_IMAGE_KHR) return nullptr;
    glGenTextures_(1, &image.texture); glBindTexture_(GL_TEXTURE_2D, image.texture);
    glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glEGLImageTargetTexture2DOES_(GL_TEXTURE_2D, image.value);
    glGenFramebuffers_(1, &image.framebuffer); glBindFramebuffer_(GL_FRAMEBUFFER, image.framebuffer);
    glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, image.texture, 0);
    if (glGetError_() != GL_NO_ERROR || glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return nullptr;
    auto pixels = std::make_shared<std::vector<uint8_t>>(size_t(frame->GetWidth()) * frame->GetHeight() * 4);
    glReadPixels_(0, 0, frame->GetWidth(), frame->GetHeight(), GL_RGBA, GL_UNSIGNED_BYTE, pixels->data());
    if (glGetError_() != GL_NO_ERROR) return nullptr;
    const EGLint sync_attributes[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, EGL_NO_NATIVE_FENCE_FD_ANDROID, EGL_NONE};
    auto sync = eglCreateSyncKHR_(display_, EGL_SYNC_NATIVE_FENCE_ANDROID, sync_attributes);
    if (sync == EGL_NO_SYNC_KHR) return nullptr;
    glFlush_();
    const int release = eglDupNativeFenceFDANDROID_(display_, sync); handles.fds.push_back(release);
    eglDestroySyncKHR_(display_, sync);
    if (release < 0 || !buffer->AddReleaseFence(release)) return nullptr;
    // DMA-buf row zero is the contracted upper-left origin, not a GL window.
    // Readback of the imported attachment preserves row order; convert RGBA to BGRA.
    for (size_t i = 0; i < pixels->size(); i += 4) std::swap((*pixels)[i], (*pixels)[i + 2]);
    return pixels;
  }
 private:
  std::mutex mutex_;
  std::string node_;
  bool attempted_ = false, ready_ = false;
  int fd_ = -1;
  uint64_t adapter_ = 0;
  void* egl_ = nullptr; void* gbm_ = nullptr;
  gbm_device* device_ = nullptr;
  EGLDisplay display_ = EGL_NO_DISPLAY;
  EGLContext context_ = EGL_NO_CONTEXT;
#define MEMBER(name) decltype(&name) name##_ = nullptr
  MEMBER(eglGetProcAddress); MEMBER(eglInitialize); MEMBER(eglTerminate); MEMBER(eglQueryString);
  MEMBER(eglBindAPI); MEMBER(eglCreateContext); MEMBER(eglDestroyContext); MEMBER(eglMakeCurrent);
  MEMBER(gbm_create_device); MEMBER(gbm_device_destroy);
  MEMBER(glGenTextures); MEMBER(glDeleteTextures); MEMBER(glBindTexture); MEMBER(glTexParameteri);
  MEMBER(glGenFramebuffers); MEMBER(glDeleteFramebuffers); MEMBER(glBindFramebuffer);
  MEMBER(glFramebufferTexture2D); MEMBER(glCheckFramebufferStatus); MEMBER(glGetError);
  MEMBER(glReadPixels); MEMBER(glFinish); MEMBER(glFlush); MEMBER(glGetString);
#undef MEMBER
  PFNEGLGETPLATFORMDISPLAYEXTPROC eglGetPlatformDisplayEXT_ = nullptr;
  PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHR_ = nullptr;
  PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHR_ = nullptr;
  PFNEGLCREATESYNCKHRPROC eglCreateSyncKHR_ = nullptr;
  PFNEGLDESTROYSYNCKHRPROC eglDestroySyncKHR_ = nullptr;
  PFNEGLDUPNATIVEFENCEFDANDROIDPROC eglDupNativeFenceFDANDROID_ = nullptr;
  PFNGLEGLIMAGETARGETTEXTURE2DOESPROC glEGLImageTargetTexture2DOES_ = nullptr;
};
GpuReader::GpuReader(const std::string& node) : state_(std::make_unique<State>(node)) {}
GpuReader::~GpuReader() = default;
std::shared_ptr<const std::vector<uint8_t>> GpuReader::Read(CefRefPtr<AlloyGuestFrame> frame) { return state_->Read(frame); }
}  // namespace alloy::reference
