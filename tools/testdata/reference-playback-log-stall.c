// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Test-only libc write fault injection in the standalone Player fixture, no engine.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pulse/pulseaudio.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>
static void maybe_stall(int fd) {
  char descriptor[64],target[4096];
  snprintf(descriptor,sizeof(descriptor),"/proc/self/fd/%d",fd);
  const ssize_t length=readlink(descriptor,target,sizeof(target)-1);
  static atomic_int stalled=0;
  if (length>0) {
    target[length]=0;
    const char* name=strrchr(target,'/');
    if (name && !strcmp(name,"/playback.jsonl") && !atomic_exchange(&stalled,1)) {
      const char message[]="PLAYBACK_EVIDENCE_STALL_150MS\n";
      ssize_t (*real_write)(int,const void*,size_t)=dlsym(RTLD_NEXT,"write");
      real_write(STDERR_FILENO,message,sizeof(message)-1);
      usleep(150000);
    }
  }
}
ssize_t write(int fd,const void* bytes,size_t count) {
  ssize_t (*real_write)(int,const void*,size_t)=dlsym(RTLD_NEXT,"write");
  maybe_stall(fd);
  return real_write(fd,bytes,count);
}
ssize_t writev(int fd,const struct iovec* vectors,int count) {
  ssize_t (*real_writev)(int,const struct iovec*,int)=dlsym(RTLD_NEXT,"writev");
  maybe_stall(fd);
  return real_writev(fd,vectors,count);
}

// Number post-resampler frames on the right channel at the device boundary.
// This makes edge truncation distinguishable from an interior loss or replay,
// while preserving the left waveform, write sizes, and exact recorder input.
// The standalone fixture has one writer and one sink-input monitor reader.
static size_t submitted_frames;
static uint32_t monitor_fragment_bytes;

int pa_stream_write(pa_stream* stream, const void* pcm, size_t bytes,
                    pa_free_cb_t release, int64_t offset, pa_seek_mode_t seek) {
  int (*real_write)(pa_stream*, const void*, size_t, pa_free_cb_t, int64_t, pa_seek_mode_t) =
      dlsym(RTLD_NEXT, "pa_stream_write");
  // The fixture sends at most 960 stereo frames per call (the silence prime).
  // Reference Player gives Pulse ownership of a copy, not the caller's buffer.
  float marked[2 * 960];
  if (bytes % (2 * sizeof(float)) || bytes > sizeof(marked) || release) abort();
  memcpy(marked, pcm, bytes);
  size_t end = submitted_frames;
  for (size_t i = 0; i < bytes / sizeof(float); i += 2) {
    if (end || marked[i] != 0.0f) marked[i + 1] = .25f + end++ / 65536.0f;
  }
  const int result = real_write(stream, marked, bytes, NULL, offset, seek);
  if (result == 0) submitted_frames = end;
  return result;
}

int pa_stream_peek(pa_stream* stream, const void** data, size_t* bytes) {
  int (*real_peek)(pa_stream*, const void**, size_t*) = dlsym(RTLD_NEXT, "pa_stream_peek");
  const int result = real_peek(stream, data, bytes);
  if (!monitor_fragment_bytes && result == 0 && *bytes) {
    const pa_buffer_attr* attributes = pa_stream_get_buffer_attr(stream);
    if (attributes) monitor_fragment_bytes = attributes->fragsize;
  }
  return result;
}

__attribute__((destructor)) static void report_native_pcm(void) {
  if (submitted_frames)
    fprintf(stderr, "PLAYBACK_NATIVE_PCM %zu %u\n", submitted_frames, monitor_fragment_bytes);
}
