// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "presentation-time-client.h"
#include "xdg-shell-client.h"

enum { kWidth = 96, kHeight = 64, kBytes = kWidth * kHeight * 4, kSlots = 4 };
#define NS UINT64_C(1000000000)

struct slot {
    struct wl_buffer *buffer;
    bool busy;
};
struct probe;
struct sample {
    struct probe *probe;
    struct wl_list link;
    uint64_t id;
    uint32_t clock_id, output;
};
struct probe {
    struct wl_display *display;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *shell;
    struct wp_presentation *presentation;
    struct wl_surface *surface;
    struct wl_callback *frame;
    struct wl_list pending;
    struct slot slots[kSlots];
    uint64_t serial, warmup_end, end;
    uint32_t clock_id;
    bool have_clock, configured, closed;
};

static uint64_t clock_ns(clockid_t id) {
    struct timespec now;
    if (clock_gettime(id, &now) < 0) {
        perror("desktop-impact clock_gettime");
        exit(1);
    }
    return (uint64_t)now.tv_sec * NS + now.tv_nsec;
}

static void sync_output(void *data, struct wp_presentation_feedback *fb, struct wl_output *output) {
    (void)fb;
    struct sample *sample = data;
    sample->output = (uint32_t)(uintptr_t)wl_output_get_user_data(output);
}

static void complete(struct sample *sample, struct wp_presentation_feedback *fb) {
    wl_list_remove(&sample->link);
    wp_presentation_feedback_destroy(fb);
    free(sample);
}

static void presented(void *data, struct wp_presentation_feedback *fb, uint32_t hi, uint32_t lo,
                      uint32_t ns, uint32_t refresh, uint32_t seq_hi, uint32_t seq_lo, uint32_t flags) {
    struct sample *sample = data;
    uint64_t received = clock_ns(CLOCK_MONOTONIC);
    printf("{\"event\":\"presented\",\"id\":%"PRIu64",\"receive_mono_ns\":%"PRIu64
           ",\"clock_id\":%u,\"output\":%u,\"present_sec\":%"PRIu64",\"present_nsec\":%u,"
           "\"refresh_ns\":%u,\"sequence\":%"PRIu64",\"flags\":%u}\n",
           sample->id, received, sample->probe->clock_id, sample->output,
           ((uint64_t)hi << 32) | lo, ns, refresh, ((uint64_t)seq_hi << 32) | seq_lo, flags);
    // Start after the first visible buffer and the opening animation, not
    // while waiting for globals/configure/first presentation.
    if (!sample->probe->warmup_end) sample->probe->warmup_end = received + NS / 2;
    complete(sample, fb);
}

static void discarded(void *data, struct wp_presentation_feedback *fb) {
    struct sample *sample = data;
    printf("{\"event\":\"discarded\",\"id\":%"PRIu64",\"receive_mono_ns\":%"PRIu64"}\n",
           sample->id, clock_ns(CLOCK_MONOTONIC));
    complete(sample, fb);
}

static const struct wp_presentation_feedback_listener feedback = {sync_output, presented, discarded};

static void frame_done(void *data, struct wl_callback *cb, uint32_t compositor_ms) {
    struct probe *probe = data;
    printf("{\"event\":\"callback\",\"id\":%"PRIu64",\"receive_mono_ns\":%"PRIu64
           ",\"compositor_ms\":%u}\n", probe->serial, clock_ns(CLOCK_MONOTONIC), compositor_ms);
    wl_callback_destroy(cb);
    probe->frame = NULL;
}
static const struct wl_callback_listener frame_listener = {frame_done};

static void release(void *data, struct wl_buffer *buffer) {
    (void)buffer;
    ((struct slot *)data)->busy = false;
}
static const struct wl_buffer_listener buffer_listener = {release};

static bool create_buffers(struct probe *probe) {
    int fd = memfd_create("alloy-desktop-impact", MFD_CLOEXEC);
    if (fd < 0) return false;
    if (ftruncate(fd, kBytes * kSlots) < 0) { close(fd); return false; }
    uint32_t *pixels = mmap(NULL, kBytes * kSlots, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED) { close(fd); return false; }
    // Two buffers per color allow alternation without rewriting or reusing
    // any allocation still owned by the compositor.
    for (size_t i = 0; i < kWidth * kHeight * kSlots; ++i)
        pixels[i] = (i / (kWidth * kHeight)) % 2 ? 0xff529ed1 : 0xffe2a75f;
    munmap(pixels, kBytes * kSlots);
    struct wl_shm_pool *pool = wl_shm_create_pool(probe->shm, fd, kBytes * kSlots);
    close(fd);
    if (!pool) return false;
    for (int i = 0; i < kSlots; ++i) {
        struct slot *slot = &probe->slots[i];
        slot->buffer = wl_shm_pool_create_buffer(pool, i * kBytes, kWidth, kHeight, kWidth * 4,
                                                WL_SHM_FORMAT_XRGB8888);
        if (!slot->buffer) { wl_shm_pool_destroy(pool); return false; }
        wl_buffer_add_listener(slot->buffer, &buffer_listener, slot);
    }
    wl_shm_pool_destroy(pool);
    return true;
}

static bool draw(struct probe *probe) {
    if (probe->frame || !probe->configured) return true;
    for (int i = probe->serial % 2; i < kSlots; i += 2) {
        struct slot *slot = &probe->slots[i];
        if (slot->busy) continue;
        struct sample *sample = calloc(1, sizeof(*sample));
        if (!sample) return false;
        struct wp_presentation_feedback *fb = wp_presentation_feedback(probe->presentation, probe->surface);
        probe->frame = wl_surface_frame(probe->surface);
        if (!fb || !probe->frame) { free(sample); return false; }
        sample->probe = probe;
        sample->id = ++probe->serial;
        sample->clock_id = probe->clock_id;
        wl_list_insert(&probe->pending, &sample->link);
        wp_presentation_feedback_add_listener(fb, &feedback, sample);
        wl_callback_add_listener(probe->frame, &frame_listener, probe);
        wl_surface_attach(probe->surface, slot->buffer, 0, 0);
        wl_surface_damage_buffer(probe->surface, 0, 0, kWidth, kHeight);
        slot->busy = true;
        uint64_t mono = clock_ns(CLOCK_MONOTONIC);
        uint64_t commit = clock_ns((clockid_t)sample->clock_id);
        wl_surface_commit(probe->surface);
        printf("{\"event\":\"commit\",\"id\":%"PRIu64",\"commit_mono_ns\":%"PRIu64
               ",\"commit_ns\":%"PRIu64",\"clock_id\":%u}\n", sample->id, mono, commit, sample->clock_id);
        break;
    }
    return true;
}

static void presentation_clock(void *data, struct wp_presentation *unused, uint32_t id) {
    (void)unused;
    struct probe *probe = data;
    probe->have_clock = true;
    probe->clock_id = id;
    printf("{\"event\":\"clock\",\"clock_id\":%u}\n", id);
}
static const struct wp_presentation_listener clock_listener = {presentation_clock};

static void ping(void *data, struct xdg_wm_base *shell, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(shell, serial);
}
static const struct xdg_wm_base_listener shell_listener = {ping};

static void output_geometry(void *data, struct wl_output *output, int32_t x, int32_t y,
                            int32_t w, int32_t h, int32_t subpixel, const char *make,
                            const char *model, int32_t transform) {
    (void)data; (void)output; (void)x; (void)y; (void)w; (void)h; (void)subpixel;
    (void)make; (void)model; (void)transform;
}
static void output_mode(void *data, struct wl_output *output, uint32_t flags, int32_t width,
                        int32_t height, int32_t millihz) {
    (void)output;
    if (flags & WL_OUTPUT_MODE_CURRENT)
        printf("{\"event\":\"output-mode\",\"output\":%u,\"width\":%d,\"height\":%d,\"millihz\":%d}\n",
               (uint32_t)(uintptr_t)data, width, height, millihz);
}
static const struct wl_output_listener output_listener = {.geometry = output_geometry, .mode = output_mode};
static void shm_format(void *data, struct wl_shm *shm, uint32_t format) {
    (void)data; (void)shm; (void)format;
}
static const struct wl_shm_listener shm_listener = {shm_format};

static void global(void *data, struct wl_registry *registry, uint32_t id, const char *name, uint32_t version) {
    struct probe *probe = data;
    if (!strcmp(name, "wl_compositor") && version >= 4) {
        probe->compositor = wl_registry_bind(registry, id, &wl_compositor_interface, 4);
    } else if (!strcmp(name, "wl_shm")) {
        probe->shm = wl_registry_bind(registry, id, &wl_shm_interface, 1);
        if (probe->shm) wl_shm_add_listener(probe->shm, &shm_listener, NULL);
    } else if (!strcmp(name, "xdg_wm_base")) {
        probe->shell = wl_registry_bind(registry, id, &xdg_wm_base_interface, 1);
        if (probe->shell) xdg_wm_base_add_listener(probe->shell, &shell_listener, probe);
    } else if (!strcmp(name, "wp_presentation")) {
        probe->presentation = wl_registry_bind(registry, id, &wp_presentation_interface, 1);
        if (probe->presentation) wp_presentation_add_listener(probe->presentation, &clock_listener, probe);
    } else if (!strcmp(name, "wl_output")) {
        struct wl_output *output = wl_registry_bind(registry, id, &wl_output_interface, 1);
        if (output) wl_output_add_listener(output, &output_listener, (void *)(uintptr_t)id);
    }
}
static void removed(void *data, struct wl_registry *registry, uint32_t id) {
    (void)data; (void)registry;
    printf("{\"event\":\"global-removed\",\"global\":%u}\n", id);
}
static const struct wl_registry_listener registry_listener = {global, removed};

static void configured(void *data, struct xdg_surface *surface, uint32_t serial) {
    xdg_surface_ack_configure(surface, serial);
    ((struct probe *)data)->configured = true;
}
static const struct xdg_surface_listener surface_listener = {configured};
static void top_configure(void *data, struct xdg_toplevel *top, int32_t w, int32_t h, struct wl_array *states) {
    (void)data; (void)top; (void)w; (void)h; (void)states;
}
static void close_window(void *data, struct xdg_toplevel *top) {
    (void)top;
    ((struct probe *)data)->closed = true;
}
static const struct xdg_toplevel_listener toplevel_listener = {.configure = top_configure, .close = close_window};

static bool create_window(struct probe *probe) {
    if (!create_buffers(probe)) return false;
    probe->surface = wl_compositor_create_surface(probe->compositor);
    if (!probe->surface) return false;
    struct xdg_surface *surface = xdg_wm_base_get_xdg_surface(probe->shell, probe->surface);
    if (!surface) return false;
    xdg_surface_add_listener(surface, &surface_listener, probe);
    struct xdg_toplevel *top = xdg_surface_get_toplevel(surface);
    if (!top) return false;
    xdg_toplevel_add_listener(top, &toplevel_listener, probe);
    xdg_toplevel_set_app_id(top, "alloy-desktop-impact");
    xdg_toplevel_set_title(top, "Alloy desktop impact probe");
    xdg_toplevel_set_min_size(top, kWidth, kHeight);
    xdg_toplevel_set_max_size(top, kWidth, kHeight);
    wl_surface_commit(probe->surface);
    return true;
}

static bool dispatch_until(struct probe *probe, uint64_t until) {
    // This single thread dispatches all pending events after every read.
    if (wl_display_prepare_read(probe->display) != 0) return false;
    int flush = wl_display_flush(probe->display);
    if (flush < 0 && errno != EAGAIN) { wl_display_cancel_read(probe->display); return false; }
    struct pollfd fd = {wl_display_get_fd(probe->display), POLLIN | (flush < 0 ? POLLOUT : 0), 0};
    uint64_t now = clock_ns(CLOCK_MONOTONIC);
    int timeout = until > now ? (int)((until - now + 999999) / 1000000) : 0;
    int rc = poll(&fd, 1, timeout);
    if (fd.revents & POLLIN) {
        if (wl_display_read_events(probe->display) < 0) return false;
    } else {
        wl_display_cancel_read(probe->display);
    }
    return !(fd.revents & (POLLERR | POLLHUP | POLLNVAL)) && (rc >= 0 || errno == EINTR) &&
           wl_display_dispatch_pending(probe->display) >= 0;
}

static bool run(struct probe *probe, uint64_t duration) {
    uint64_t startup_deadline = clock_ns(CLOCK_MONOTONIC) + 10 * NS;
    while (!probe->closed) {
        uint64_t now = clock_ns(CLOCK_MONOTONIC);
        if (!probe->surface && probe->have_clock && probe->compositor && probe->shm && probe->shell &&
            !create_window(probe)) return false;
        if (!probe->end && probe->warmup_end && now >= probe->warmup_end) {
            probe->end = now + duration;
            printf("{\"event\":\"start\",\"mono_ns\":%"PRIu64",\"end_mono_ns\":%"PRIu64"}\n", now, probe->end);
        }
        if (!probe->end && now >= startup_deadline) {
            fputs("No visible wp_presentation feedback during probe startup.\n", stderr);
            return false;
        }
        if (probe->end && now >= probe->end) break;
        if (!draw(probe) || !dispatch_until(probe, probe->end ? probe->end :
            probe->warmup_end ? probe->warmup_end : startup_deadline)) return false;
    }
    if (probe->closed) return false;
    // Retire in-flight feedback without adding any commits or extending the
    // sampling interval. Unresolved commits remain explicit in the receipt.
    const uint64_t drain = probe->end + NS / 4;
    while (!probe->closed && !wl_list_empty(&probe->pending) && clock_ns(CLOCK_MONOTONIC) < drain)
        if (!dispatch_until(probe, drain)) return false;
    struct sample *sample;
    wl_list_for_each(sample, &probe->pending, link)
        printf("{\"event\":\"pending\",\"id\":%"PRIu64"}\n", sample->id);
    printf("{\"event\":\"end\",\"mono_ns\":%"PRIu64"}\n", clock_ns(CLOCK_MONOTONIC));
    return !probe->closed;
}

int main(int argc, char **argv) {
    char *tail = NULL;
    errno = 0;
    long seconds = argc == 2 ? strtol(argv[1], &tail, 10) : 0;
    if (!tail || *tail || errno || seconds <= 0 || seconds > INT_MAX / 1000) {
        fputs("Usage: alloy_desktop_impact_probe SECONDS\n", stderr);
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct probe probe = {.display = wl_display_connect(NULL)};
    if (!probe.display) { perror("Connect desktop-impact probe to Wayland"); return 1; }
    wl_list_init(&probe.pending);
    struct wl_registry *registry = wl_display_get_registry(probe.display);
    bool ok = registry && wl_registry_add_listener(registry, &registry_listener, &probe) == 0 &&
              run(&probe, (uint64_t)seconds * NS);
    wl_display_disconnect(probe.display);
    struct sample *sample, *next;
    wl_list_for_each_safe(sample, next, &probe.pending, link) { wl_list_remove(&sample->link); free(sample); }
    if (!ok || ferror(stdout)) {
        fputs("Desktop-impact probe failed; keep the probe receipt.\n", stderr);
        return 1;
    }
    return 0;
}
