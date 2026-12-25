// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/reference_picture.h"
#include "brave/alloy/guest/media/reference_acquire_fence.h"
#include "brave/alloy/guest/media/reference_picture_admission.h"
#include "brave/alloy/guest/media/reference_readback_destination.h"
#include "brave/alloy/guest/media/reference_readback_order.h"
#include <array>
#include <chrono>
#include <climits>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <mutex>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include "third_party/angle/include/EGL/egl.h"
#include "third_party/angle/include/EGL/eglext.h"
#include "third_party/angle/include/GLES3/gl3.h"
#include "third_party/angle/include/GLES2/gl2ext.h"
#include "third_party/minigbm/src/gbm.h"
#include "third_party/minigbm/src/external/xe_drm.h"
namespace alloy::reference {
namespace {
using ReadbackClock = std::chrono::steady_clock;

uint64_t ReadbackElapsedUs(ReadbackClock::time_point start) {
  return std::chrono::duration_cast<std::chrono::microseconds>(ReadbackClock::now() - start).count();
}

template <typename Operation>
bool TimeReadbackStage(uint64_t& elapsed_us, Operation op) {
  const auto start = ReadbackClock::now();
  const bool ok = op();
  elapsed_us = ReadbackElapsedUs(start);
  return ok;
}

int DrmIoctl(int fd, unsigned long request, void* data) {
  int result;
  do { result = ioctl(fd, request, data); } while (result < 0 && errno == EINTR);
  return result;
}

std::optional<drm_xe_mem_region> FindXeSystemMemory(int fd) {
  char driver[3] = {};
  drm_version version{};
  version.name = driver;
  version.name_len = sizeof(driver);
  // Driver-specific ioctl numbers overlap those of unrelated DRM drivers.
  if (DrmIoctl(fd, DRM_IOCTL_VERSION, &version) || version.name_len != 2 ||
      memcmp(driver, "xe", 2)) return {};
  drm_xe_device_query query{};
  query.query = DRM_XE_DEVICE_QUERY_MEM_REGIONS;
  if (DrmIoctl(fd, DRM_IOCTL_XE_DEVICE_QUERY, &query) ||
      query.size < sizeof(drm_xe_query_mem_regions)) return {};
  std::vector<uint8_t> bytes(query.size);
  query.data = reinterpret_cast<uintptr_t>(bytes.data());
  if (DrmIoctl(fd, DRM_IOCTL_XE_DEVICE_QUERY, &query) || query.size != bytes.size()) return {};
  drm_xe_query_mem_regions header{};
  memcpy(&header, bytes.data(), sizeof(header));
  if (header.num_mem_regions > (bytes.size() - sizeof(header)) / sizeof(drm_xe_mem_region)) return {};
  for (size_t i = 0; i < header.num_mem_regions; ++i) {
    drm_xe_mem_region region{};
    memcpy(&region, bytes.data() + sizeof(header) + i * sizeof(region), sizeof(region));
    if (region.mem_class == DRM_XE_MEM_REGION_CLASS_SYSMEM && region.instance < 32)
      return region;
  }
  return {};
}

int AllocateCachedXeDmaBuf(int fd, const drm_xe_mem_region& region, size_t extent) {
  drm_xe_gem_create gem{};
  gem.size = extent;
  gem.placement = uint32_t{1} << region.instance;
  // DRM_XE_GEM_CREATE_FLAG_NO_COMPRESSION, absent from the older pinned
  // minigbm UAPI. Older Xe devices may reject it; use ordinary GBM then.
  gem.flags = 1u << 3;
  gem.cpu_caching = DRM_XE_GEM_CPU_CACHING_WB;
  if (DrmIoctl(fd, DRM_IOCTL_XE_GEM_CREATE, &gem)) return -1;
  drm_prime_handle prime{};
  prime.handle = gem.handle;
  prime.flags = DRM_CLOEXEC | DRM_RDWR;
  const int result = DrmIoctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime);
  drm_gem_close close_handle{};
  close_handle.handle = gem.handle;
  DrmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &close_handle);
  return result ? -1 : prime.fd;
}
}  // namespace

class GpuReader::State {
 public:
  explicit State(std::string node) : node_(std::move(node)) {}
  ~State() {
    if (display_ != EGL_NO_DISPLAY) {
      if (context_ != EGL_NO_CONTEXT) eglDestroyContext_(display_, context_);
      for (auto& slot : staging_)
        if (slot.target.image != EGL_NO_IMAGE_KHR)
          eglDestroyImageKHR_(display_, slot.target.image);
      eglTerminate_(display_);
    }
    for (auto& slot : staging_) FreeStagingStorage(slot);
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
    LOAD(gbm_, gbm_bo_create_with_modifiers2); LOAD(gbm_, gbm_bo_destroy);
    LOAD(gbm_, gbm_bo_get_modifier); LOAD(gbm_, gbm_bo_get_plane_count);
    LOAD(gbm_, gbm_bo_get_fd); LOAD(gbm_, gbm_bo_get_stride); LOAD(gbm_, gbm_bo_get_offset);
#undef LOAD
#define PROC(name) name##_ = reinterpret_cast<decltype(name##_)>(eglGetProcAddress_(#name)); if (!name##_) return false
    PROC(eglGetPlatformDisplayEXT); PROC(eglCreateImageKHR); PROC(eglDestroyImageKHR);
    PROC(eglCreateSyncKHR); PROC(eglDestroySyncKHR); PROC(eglDupNativeFenceFDANDROID);
    PROC(glGenTextures); PROC(glDeleteTextures); PROC(glBindTexture); PROC(glTexParameteri);
    PROC(glEGLImageTargetTexture2DOES); PROC(glGenFramebuffers); PROC(glDeleteFramebuffers);
    PROC(glBindFramebuffer); PROC(glFramebufferTexture2D); PROC(glCheckFramebufferStatus);
    PROC(glGetError); PROC(glBlitFramebuffer); PROC(glFlush); PROC(glGetString);
#undef PROC
    fd_ = open(node_.c_str(), O_RDWR | O_CLOEXEC);
    struct stat metadata = {};
    if (fd_ < 0 || fstat(fd_, &metadata) || !S_ISCHR(metadata.st_mode)) return false;
    adapter_ = metadata.st_rdev;
    xe_system_memory_ = FindXeSystemMemory(fd_);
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
  std::shared_ptr<const PixelStorage> Read(CefRefPtr<AlloyGuestFrame> frame) {
    std::lock_guard lock(sync_mutex_);
    auto pending = Submit(frame, ReadbackSlots::kCapacity);
    return pending ? pending->Complete().pixels : nullptr;
  }

  std::shared_ptr<PendingReadback> Submit(CefRefPtr<AlloyGuestFrame> frame, size_t slot) {
    const auto started = ReadbackClock::now();
    std::lock_guard lock(mutex_);
    if (!attempted_) { attempted_ = true; ready_ = Initialize(); }
    auto buffer = frame->GetGpuBuffer();
    if (!ready_ || failed_ || !buffer || buffer->GetAdapterDevice() != adapter_ ||
        frame->GetWidth() <= 0 || frame->GetHeight() <= 0 ||
        buffer->GetDrmFormat() != GBM_FORMAT_ARGB8888 || !buffer->GetPlaneCount() || buffer->GetPlaneCount() > 4)
      return nullptr;
    if (!eglBindAPI_(EGL_OPENGL_ES_API) ||
        !eglMakeCurrent_(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, context_)) return nullptr;
    struct Current {
      State& api;
      ~Current() { api.eglMakeCurrent_(api.display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT); }
    } current{*this};
    const auto* renderer = glGetString_(GL_RENDERER);
    if (!renderer || strstr(reinterpret_cast<const char*>(renderer), "llvmpipe") ||
        strstr(reinterpret_cast<const char*>(renderer), "SwiftShader")) return nullptr;
    const int width = frame->GetWidth(), height = frame->GetHeight();
    auto& staging = staging_[slot];
    const bool recreate = staging.width != width || staging.height != height;
    uint64_t staging_setup_us = 0;
    if (recreate && !TimeReadbackStage(staging_setup_us, [&] { return RecreateStaging(staging, width, height); }))
      return nullptr;
    Attachment source;
    if (!ImportSource(buffer, width, height, source)) {
      DestroyAttachment(source);
      return nullptr;
    }
    auto transfer = std::make_shared<Transfer>(*this, staging, started);
    transfer->timing.staging_recreated = recreate;
    transfer->timing.staging_setup_us = staging_setup_us;
    transfer->timing.setup_us = ReadbackElapsedUs(started) - staging_setup_us;
    transfer->timing.destination_reprovisioned = TimeReadbackStage(
        transfer->timing.destination_setup_us, [&] { return destinations_.SetGeometry(width, height); });
    TimeReadbackStage(transfer->timing.destination_us, [&] {
      transfer->destination = destinations_.Take();
      return bool(transfer->destination);
    });
    if (!transfer->destination) {
      DestroyAttachment(source);
      return nullptr;
    }
    transfer->buffer = buffer;
    transfer->source = source.framebuffer;
    transfer->submission = SubmitReadbackInOrder(*transfer);
    transfer->buffer = nullptr;
    const auto cleanup_start = ReadbackClock::now();
    DestroyAttachment(source);
    transfer->timing.setup_us += ReadbackElapsedUs(cleanup_start);
    if (transfer->submission == ReadbackSubmission::kFailed) {
      failed_ = true;
      return nullptr;
    }
    return transfer;
  }

  void OnSessionClosed() {
    std::lock_guard lock(mutex_);
    // OnClosed retires producer credits. This does not assert GPU completion.
    unretired_ = nullptr;
  }

 private:
  struct ScopedFd {
    int value = -1;
    void Reset() { if (value >= 0) close(std::exchange(value, -1)); }
    ~ScopedFd() { Reset(); }
  };
  struct Attachment {
    EGLImageKHR image = EGL_NO_IMAGE_KHR;
    GLuint texture = 0, framebuffer = 0;
  };
  struct Staging {
    Attachment target;
    gbm_bo* bo = nullptr;
    int fd = -1, width = 0, height = 0;
    size_t pitch = 0, extent = 0;
    void* mapping = MAP_FAILED;
    bool cached_xe = false;
  };

  // A staged identity-only readback can need a destination even when the
  // recorder is full. Also allow the active encoder, latest picture, snapshot
  // command, synchronous read and virtual display front to hold one each.
  using Destinations = ReadbackDestinations<
      PictureAdmission::kRecorderCapacity + ReadbackSlots::kCapacity + 5>;

  struct Transfer : PendingReadback, std::enable_shared_from_this<Transfer> {
    State& reader;
    Staging& staging;
    ReadbackClock::time_point started;
    CefRefPtr<AlloyGpuBuffer> buffer;
    GLuint source = 0;
    ScopedFd release;
    Destinations::Lease destination;
    ReadbackTiming timing;
    ReadbackSubmission submission = ReadbackSubmission::kFailed;

    Transfer(State& reader, Staging& staging, ReadbackClock::time_point started)
        : reader(reader), staging(staging), started(started) {
      timing.cached_xe = staging.cached_xe;
    }

    CompletedReadback Complete() override {
      const bool ok = CompleteReadbackInOrder(*this, submission);
      release.Reset();
      timing.total_us = ReadbackElapsedUs(started);
      // An uncertain fence or CPU coherency failure must poison the reader,
      // including after an interactive failure. The slot is never recycled.
      if (!ok) reader.failed_ = true;
      // Reuse the transfer's existing ownership block. The immutable pixels
      // keep only this lease alive, not a source frame, fence, or staging slot.
      return {ok ? std::shared_ptr<const PixelStorage>(shared_from_this(), &destination.pixels())
                 : nullptr, timing};
    }

    bool WaitAcquire() {
      return TimeReadbackStage(timing.acquire_us, [&] {
        ScopedFd acquire{buffer->CopyAcquireFence()};
        return WaitForReadbackAcquireFence(acquire.value);
      });
    }
    bool Blit() {
      return TimeReadbackStage(timing.blit_us, [&] { return reader.BlitToStaging(staging, source); });
    }
    bool ExportAndRegisterFence() {
      return TimeReadbackStage(timing.register_us, [&] {
        release.value = reader.ExportFence();
        return release.value >= 0 && buffer->AddReleaseFence(release.value);
      });
    }
    void QuarantineSource() { reader.unretired_ = buffer; }
    bool WaitRelease() {
      return TimeReadbackStage(timing.release_wait_us, [&] {
        return WaitForReadbackAcquireFence(release.value);
      });
    }
    bool BeginCpuRead() {
      return TimeReadbackStage(timing.begin_cpu_us, [&] {
        return MapStaging(staging) && SyncCpuAccess(staging, DMA_BUF_SYNC_START);
      });
    }
    bool CopyRows() {
      return TimeReadbackStage(timing.copy_us, [&] {
        destination.CopyRows(staging.mapping, staging.pitch);
        return true;
      });
    }
    bool EndCpuRead() {
      return TimeReadbackStage(timing.end_cpu_us, [&] { return SyncCpuAccess(staging, DMA_BUF_SYNC_END); });
    }
  };

  static void AppendPlane(std::vector<EGLint>& attributes, size_t i, int fd,
                          EGLint stride, EGLint offset, uint64_t modifier) {
    static constexpr EGLint fds[] = {EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE3_FD_EXT};
    static constexpr EGLint strides[] = {EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT, EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT};
    static constexpr EGLint offsets[] = {EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT};
    static constexpr EGLint lo[] = {EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT};
    static constexpr EGLint hi[] = {EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT};
    attributes.insert(attributes.end(), {fds[i], fd, strides[i], stride, offsets[i], offset});
    if (modifier != ((uint64_t{1} << 56) - 1))
      attributes.insert(attributes.end(), {lo[i], static_cast<EGLint>(modifier & 0xffffffff),
                                          hi[i], static_cast<EGLint>(modifier >> 32)});
  }

  bool ImportSource(CefRefPtr<AlloyGpuBuffer> buffer, int width, int height, Attachment& source) {
    std::array<ScopedFd, 4> handles;
    std::vector<EGLint> attributes{EGL_WIDTH, width, EGL_HEIGHT, height,
        EGL_LINUX_DRM_FOURCC_EXT, static_cast<EGLint>(buffer->GetDrmFormat())};
    for (size_t i = 0; i < buffer->GetPlaneCount(); ++i) {
      int fd = buffer->CopyPlaneHandle(i); handles[i].value = fd;
      auto stride = buffer->GetPlaneStride(i); auto offset = buffer->GetPlaneOffset(i);
      if (fd < 0 || !stride || stride > INT_MAX || offset > INT_MAX) return false;
      AppendPlane(attributes, i, fd, stride, offset, buffer->GetModifier());
    }
    return Attach(attributes, source);
  }

  bool Attach(std::vector<EGLint>& attributes, Attachment& target) {
    attributes.push_back(EGL_NONE);
    target.image = eglCreateImageKHR_(display_, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes.data());
    if (target.image == EGL_NO_IMAGE_KHR) return false;
    glGenTextures_(1, &target.texture); glBindTexture_(GL_TEXTURE_2D, target.texture);
    glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glEGLImageTargetTexture2DOES_(GL_TEXTURE_2D, target.image);
    glGenFramebuffers_(1, &target.framebuffer); glBindFramebuffer_(GL_FRAMEBUFFER, target.framebuffer);
    glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target.texture, 0);
    return glGetError_() == GL_NO_ERROR && glCheckFramebufferStatus_(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
  }

  void DestroyAttachment(Attachment& target) {
    if (target.framebuffer) glDeleteFramebuffers_(1, &target.framebuffer);
    if (target.texture) glDeleteTextures_(1, &target.texture);
    if (target.image != EGL_NO_IMAGE_KHR) eglDestroyImageKHR_(display_, target.image);
    target = {};
  }

  void FreeStagingStorage(Staging& staging) {
    if (staging.mapping != MAP_FAILED) munmap(staging.mapping, staging.extent);
    if (staging.fd >= 0) close(staging.fd);
    if (staging.bo) gbm_bo_destroy_(staging.bo);
    staging = {};
  }

  bool RecreateStaging(Staging& staging, int width, int height) {
    DestroyAttachment(staging.target);
    FreeStagingStorage(staging);
    if (xe_system_memory_) {
      if (const auto layout = CachedReadbackLayout(width, height, xe_system_memory_->min_page_size)) {
        staging.fd = AllocateCachedXeDmaBuf(fd_, *xe_system_memory_, layout->extent);
        if (staging.fd >= 0) {
          staging.pitch = layout->pitch;
          staging.extent = layout->extent;
          if (AttachStaging(staging, width, height)) {
            staging.cached_xe = true;
            return true;
          }
          DestroyAttachment(staging.target);
          FreeStagingStorage(staging);
        }
      }
    }
    return AllocateGbmStaging(staging, width, height) && AttachStaging(staging, width, height);
  }

  static constexpr uint64_t kLinearModifier = 0;  // DRM_FORMAT_MOD_LINEAR

  bool AllocateGbmStaging(Staging& staging, int width, int height) {
    auto* bo = staging.bo = gbm_bo_create_with_modifiers2_(device_, width, height,
        GBM_FORMAT_ARGB8888, &kLinearModifier, 1, GBM_BO_USE_RENDERING);
    if (!bo || gbm_bo_get_modifier_(bo) != kLinearModifier || gbm_bo_get_plane_count_(bo) != 1 ||
        gbm_bo_get_offset_(bo, 0) != 0) return false;
    staging.fd = gbm_bo_get_fd_(bo);
    if (staging.fd < 0) return false;
    staging.pitch = gbm_bo_get_stride_(bo);
    const off_t extent = lseek(staging.fd, 0, SEEK_END);
    if (extent <= 0 || uint64_t(extent) > SIZE_MAX || staging.pitch < uint64_t(width) * 4 ||
        staging.pitch > INT_MAX || size_t(extent) / staging.pitch < size_t(height)) return false;
    staging.extent = size_t(extent);
    return true;
  }

  bool AttachStaging(Staging& staging, int width, int height) {
    std::vector<EGLint> attributes{EGL_WIDTH, width, EGL_HEIGHT, height,
        EGL_LINUX_DRM_FOURCC_EXT, GBM_FORMAT_ARGB8888};
    AppendPlane(attributes, 0, staging.fd, staging.pitch, 0, kLinearModifier);
    if (!Attach(attributes, staging.target)) return false;
    staging.width = width;
    staging.height = height;
    return true;
  }

  bool BlitToStaging(const Staging& staging, GLuint source) {
    glBindFramebuffer_(GL_READ_FRAMEBUFFER, source);
    glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, staging.target.framebuffer);
    const int width = staging.width, height = staging.height;
    glBlitFramebuffer_(0, 0, width, height, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    return glGetError_() == GL_NO_ERROR;
  }

  int ExportFence() {
    const EGLint sync_attributes[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, EGL_NO_NATIVE_FENCE_FD_ANDROID, EGL_NONE};
    auto sync = eglCreateSyncKHR_(display_, EGL_SYNC_NATIVE_FENCE_ANDROID, sync_attributes);
    if (sync == EGL_NO_SYNC_KHR) return -1;
    glFlush_();
    const int release = eglDupNativeFenceFDANDROID_(display_, sync);
    eglDestroySyncKHR_(display_, sync);
    return release;
  }

  static bool MapStaging(Staging& staging) {
    if (staging.mapping == MAP_FAILED)
      staging.mapping = mmap(nullptr, staging.extent, PROT_READ, MAP_SHARED, staging.fd, 0);
    return staging.mapping != MAP_FAILED;
  }

  static bool SyncCpuAccess(const Staging& staging, uint64_t mode) {
    dma_buf_sync sync{mode | DMA_BUF_SYNC_READ};
    int result;
    do { result = ioctl(staging.fd, DMA_BUF_IOCTL_SYNC, &sync); }
    while (result < 0 && (errno == EINTR || errno == EAGAIN));
    return result == 0;
  }

  std::mutex mutex_, sync_mutex_;
  std::array<Staging, ReadbackSlots::kCapacity + 1> staging_;
  Destinations destinations_;
  std::optional<drm_xe_mem_region> xe_system_memory_;
  CefRefPtr<AlloyGpuBuffer> unretired_;
  std::string node_;
  bool attempted_ = false, ready_ = false;
  std::atomic<bool> failed_ = false;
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
  MEMBER(gbm_bo_create_with_modifiers2); MEMBER(gbm_bo_destroy);
  MEMBER(gbm_bo_get_modifier); MEMBER(gbm_bo_get_plane_count);
  MEMBER(gbm_bo_get_fd); MEMBER(gbm_bo_get_stride); MEMBER(gbm_bo_get_offset);
  MEMBER(glGenTextures); MEMBER(glDeleteTextures); MEMBER(glBindTexture); MEMBER(glTexParameteri);
  MEMBER(glGenFramebuffers); MEMBER(glDeleteFramebuffers); MEMBER(glBindFramebuffer);
  MEMBER(glFramebufferTexture2D); MEMBER(glCheckFramebufferStatus); MEMBER(glGetError);
  MEMBER(glBlitFramebuffer); MEMBER(glFlush); MEMBER(glGetString);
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
std::shared_ptr<const PixelStorage> GpuReader::Read(CefRefPtr<AlloyGuestFrame> frame) { return state_->Read(frame); }
std::shared_ptr<GpuReader::PendingReadback> GpuReader::Submit(CefRefPtr<AlloyGuestFrame> frame, size_t slot) {
  return slot < ReadbackSlots::kCapacity ? state_->Submit(frame, slot) : nullptr;
}
void GpuReader::OnSessionClosed() { state_->OnSessionClosed(); }
}  // namespace alloy::reference
