<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Regular-view GPU frames and shared `AlloyGpuBuffer`

`include/alloy/alloy_gpu.h` exposes the shared experimental GPU frame lease
(`AlloyGpuBuffer`) and regular in-process off-screen rendering (OSR) frame
binding (`AlloyBindBrowserGpuFrames`, `AlloyOsrFrame`, `AlloyOsrFrameHandler`,
`AlloyOsrFrameBinding`). Regular OSR and guest views share the same
`AlloyGpuBuffer` lease type and the same Linux GBM/EGL DMA-BUF copier,
sync-file retirement worker, and GPU recovery state machine in
`src/brave/alloy/gpu/`.

See [experimental API](experimental-api.md), [building a browser](building-a-browser.md),
[guest GPU and media leases](guest-media.md), and the [status API](status-api.md).

## Headless Ozone and render-node requirement

On Linux, Alloy delivers regular OSR GPU frames without owning a Wayland or
X11 display connection. Launch the browser process with:

- `--ozone-platform=headless` (connect copy and paste [through your app](app-clipboard.md))
- `--alloy-headless-render-node=/dev/dri/renderDN` (canonical DRM render node,
  major 226, minor 128..255, opened with `O_NOFOLLOW`)

The embedding app stays on Wayland or X11 and imports the exported DMA-BUF
planes into its own renderer (EGL, Vulkan, Wayland, or Qt RHI). Query
`AlloyQueryCapability(ALLOY_CAPABILITY_REGULAR_GPU_FRAMES)` on browser UI to
check readiness and inspect the diagnostic reason when unavailable. When
prerequisites are present, that query runs a live native GBM/EGL `Initialize()`
and `Probe()` on browser UI, so cache the result rather than polling it in a
loop (it can also be stricter than `AlloyBindBrowserGpuFrames`, which does not
run `Probe()` at bind time and instead relies on copy-failure fallback).

## Binding a regular OSR browser

Call `AlloyBindBrowserGpuFrames(browser, handler, render_node, frame_slots,
byte_budget)` for a regular windowless `CefBrowser` (not a guest runtime):

- `render_node` must match a canonical `/dev/dri/renderDN` path.
- `frame_slots` must be in `[2, 64]`.
- `byte_budget` must be at least 1 MiB (`1048576` bytes).
- Only one active binding is allowed per browser identifier.

Returns `NULL` for invalid arguments, non-OSR browsers, guest runtime
browsers, non-Linux builds, or an already bound browser.

If `--ozone-platform=headless`, `--alloy-headless-render-node` matches
`render_node`, GPU compositing is enabled, and native GBM/EGL copier creation
succeeds, delivery starts in `ALLOY_GPU_FRAME_MODE_GPU`. Otherwise delivery
starts in `ALLOY_GPU_FRAME_MODE_CPU_ONLY` and emits
`OnGpuModeChanged(ALLOY_GPU_FRAME_MODE_CPU_ONLY, reason)`.

## Frame delivery, surfaces, and budgets

Callbacks run on one dedicated serialized sequence per binding so a slow app
cannot block CEF UI or native paint callbacks. Both main views and popups are
delivered through `AlloyOsrFrameHandler::OnFrame`:

- `GetSurface() == 0` for `PET_VIEW`
- `GetSurface() == 1` for `PET_POPUP`

Check `frame->GetGpuBuffer()` on every frame; delivery can switch between GPU
and CPU without renegotiation:

- **GPU frame:** `GetGpuBuffer()` is non-null, `GetStride()` is `0`, and
  `ReadPixels()` returns `0` (never a hidden CPU readback). `GetByteSize()`
  charges conservative full plane FD extents.
- **CPU frame:** `GetGpuBuffer()` is `NULL`, `GetStride()` is `width * 4`, and
  `ReadPixels()` copies immutable premultiplied BGRA8 sRGB pixels (upper-left
  origin).

When `frame_slots` or `byte_budget` is exhausted (including retained frames
and frames awaiting release-fence retirement), new frames are dropped and
`GetDroppedCount()` advances on that surface.

## Lease ownership and fence rules

- Borrowed CEF `OnAcceleratedPaint` FDs never escape the callback. Alloy copies
  into owned DMA-BUF storage using system `libEGL.so.1` and `libgbm.so.1`
  (caching renderable `ARGB8888` modifiers once during `Initialize()`), calls
  `glFinish()` via `GpuCopyDrain` before returning source handles, and restores
  prior EGL display/context/surface/API state.
- `CopyPlaneHandle(plane)` and `CopyAcquireFence()` return new app-owned
  `FD_CLOEXEC` descriptors (or `-1`). Wait or import the acquire `sync_file`
  before reading.
- Every asynchronous GPU consumer must call `AddReleaseFence(fence_fd)` (which
  duplicates the caller's FD; thread-safe) before dropping its final reference.
  If registration fails, do not assume reuse is safe.
- Storage and slot credits stay held until the final reference drops AND every
  registered consumer fence has ended, by completing or by failing, on the
  process-owned asynchronous `GpuRetirements` worker. One failed fence does not
  release storage that another pending fence still covers. Retained frames and
  `AlloyGpuBuffer` leases stay valid after `Unbind()` and browser close
  (including pending release fences registered before unbind).
- `Unbind()` restores the browser's prior shared-texture preference instead of
  forcibly disabling it, and its normal paint path: the original
  `CefRenderHandler` gets a fresh picture and later paints again, also without
  GPU compositing.
- No app fence is waited on a native paint or UI callback.

## GPU loss, fallback, and recovery

Alloy monitors GPU process exits (`GpuProcessHost::AddAlloyGpuCrashCallback`),
Viz capture stops (`OnStopped`), `GpuCopier::Copy` failures, copier
initialization failures, and release-fence errors:

1. On outage or failure, Alloy switches the browser's shared-texture capture
   off (`SetAlloySharedTexture(false)`), resets the copier, emits
   `OnGpuModeChanged(ALLOY_GPU_FRAME_MODE_CPU_FALLBACK, reason)`, and delivers
   CPU frames while polling recovery every 100 ms.
2. Recovery requires observed `PET_VIEW` CPU progress, a healthy replacement
   GPU service (or elapsed exponential backoff starting at 100 ms for copy
   failures), and a newly initialized native copier.
3. `OnGpuModeChanged(ALLOY_GPU_FRAME_MODE_GPU, "")` fires only after the first
   recovered GPU frame is successfully copied.
4. When repeated failures reach Chromium's crash budget (default 3 failures
   within the mode's forgiveness interval), the binding latches
   `ALLOY_GPU_FRAME_MODE_CPU_ONLY` for the remainder of the binding lifetime.

## Verification

Unit coverage lives in `alloy_gpu_unittests`, `alloy_guest_gpu_lease_unittests`,
`alloy_guest_stream_unittests`, `alloy_status_unittests`, and
`alloy_status_boundary_unittests`. The standalone SDK consumer example is
`tools/guest_test_support/sdk_examples/regular_gpu_osr.cc` (compile strictly
against an unpacked `alloy-*-linux-x64` SDK archive with `-ldl`).
