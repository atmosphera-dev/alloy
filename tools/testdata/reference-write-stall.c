// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Test-only libpulse interposer. Keep the real server, PCM and restart.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <inttypes.h>
#include <pulse/pulseaudio.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static _Thread_local pa_threaded_mainloop *owner_loop;
static pa_threaded_mainloop *playback_loop;
static pa_stream_notify_cb_t underflow;
static void *underflow_data;
static bool stalled, underrun;
static int64_t underrun_index;
static pthread_mutex_t restart_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t restart_ready = PTHREAD_COND_INITIALIZER;
static bool write_done;
static bool long_stall;
static bool jitter, jitter_seeded, jitter_replayed, jitter_window_finished;
static _Thread_local bool jitter_replaying;
static int64_t jitter_index;

int64_t pa_stream_get_underflow_index(const pa_stream *stream) {
  int64_t (*real)(const pa_stream *) = dlsym(RTLD_NEXT, "pa_stream_get_underflow_index");
  return jitter_replaying ? jitter_index : real(stream);
}

pa_threaded_mainloop *pa_threaded_mainloop_new(void) {
  pa_threaded_mainloop *(*real)(void) = dlsym(RTLD_NEXT, "pa_threaded_mainloop_new");
  return owner_loop = real();
}

static void observe_underflow(pa_stream *stream, void *unused) {
  (void)unused;
  if (jitter) {
    const int64_t index = pa_stream_get_underflow_index(stream);
    if (!jitter_seeded && index > 7680) {
      // Hold one real startup notification until the native cursor is running
      // well beyond it. Only its delivery is simulated; keep server PCM real.
      pthread_mutex_lock(&restart_lock);
      jitter_seeded = true;
      jitter_index = index;
      pthread_cond_signal(&restart_ready);
      pthread_mutex_unlock(&restart_lock);
      fprintf(stderr, "PLAYBACK_JITTER_SEED %" PRId64 "\n", index);
      return;
    }
    if (jitter_replayed && !jitter_window_finished)
      fprintf(stderr, "PLAYBACK_JITTER_NATIVE_UNDERRUN %" PRId64 "\n", index);
  }
  underflow(stream, underflow_data);
  if (!stalled || underrun) return;
  underrun_index = pa_stream_get_underflow_index(stream);
  underrun = true;
  pa_threaded_mainloop_signal(playback_loop, 0);
}

void pa_stream_set_underflow_callback(pa_stream *stream, pa_stream_notify_cb_t callback, void *data) {
  void (*real)(pa_stream *, pa_stream_notify_cb_t, void *) =
      dlsym(RTLD_NEXT, "pa_stream_set_underflow_callback");
  playback_loop = owner_loop;
  jitter = getenv("ALLOY_TEST_JITTER") != NULL;
  long_stall = getenv("ALLOY_TEST_LONG_STALL") != NULL;
  underflow = callback;
  underflow_data = data;
  real(stream, observe_underflow, NULL);
}

static bool contains_marker(const float *pcm, size_t bytes, unsigned sequence) {
  // Check the whole chunk: an earlier startup recovery may have faded the
  // beginning of this packet, or Pulse may split it across native writes.
  for (size_t i = bytes / sizeof(float); i; --i)
    if (pcm[i - 1] == .125f + sequence / 512.0f) return true;
  return false;
}

int pa_stream_write(pa_stream *stream, const void *pcm, size_t bytes,
                    pa_free_cb_t free_cb, int64_t offset, pa_seek_mode_t seek) {
  int (*real)(pa_stream *, const void *, size_t, pa_free_cb_t, int64_t, pa_seek_mode_t) =
      dlsym(RTLD_NEXT, "pa_stream_write");
  // Packet identity survives partial native writes. The long stall must hit
  // after the controller has acquired its initial one-second target.
  const bool inject = !stalled && contains_marker(pcm, bytes, long_stall ? 125 : 12);
  if (jitter && !jitter_replayed && inject) {
    jitter_replayed = true;
    jitter_replaying = true;
    underflow(stream, underflow_data);
    jitter_replaying = false;
    fprintf(stderr, "PLAYBACK_JITTER_REPLAY %" PRId64 "\n", jitter_index);
  }
  if (jitter) {
    if (contains_marker(pcm, bytes, 60)) jitter_window_finished = true;
    return real(stream, pcm, bytes, free_cb, offset, seek);
  }
  if (inject) {
    stalled = true;
    fputs("PLAYBACK_NATIVE_WRITE_STALLED\n", stderr);
    while (!underrun) pa_threaded_mainloop_wait(playback_loop);
    fprintf(stderr, "PLAYBACK_NATIVE_UNDERRUN %" PRId64 "\n", underrun_index);
    // Leave a definite source backlog after the observed underrun, regardless
    // of sink phase. No other thread writes this stream while we wait.
    pa_threaded_mainloop_unlock(playback_loop);
    nanosleep(&(struct timespec){.tv_nsec = long_stall ? 600000000 : 10000000}, NULL);
    if (long_stall) fputs("PLAYBACK_600MS_STALL_OVER\n", stderr);
    pa_threaded_mainloop_lock(playback_loop);
  }
  int result = real(stream, pcm, bytes, free_cb, offset, seek);
  if (inject) {
    pthread_mutex_lock(&restart_lock);
    write_done = true;
    pthread_cond_signal(&restart_ready);
    pthread_mutex_unlock(&restart_lock);
  }
  return result;
}

void alloy_wait_for_stalled_write(void) {
  pthread_mutex_lock(&restart_lock);
  while (!write_done) pthread_cond_wait(&restart_ready, &restart_lock);
  pthread_mutex_unlock(&restart_lock);
}

void alloy_wait_for_jitter_seed(void) {
  pthread_mutex_lock(&restart_lock);
  while (!jitter_seeded) pthread_cond_wait(&restart_ready, &restart_lock);
  pthread_mutex_unlock(&restart_lock);
}
