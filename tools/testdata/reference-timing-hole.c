// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Standalone fixture only: an unavailable sample on an otherwise READY stream.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pulse/pulseaudio.h>
#include <stdatomic.h>
#include <stdio.h>
const pa_timing_info* pa_stream_get_timing_info(pa_stream* stream) {
  const pa_timing_info* (*real_get)(pa_stream*)=dlsym(RTLD_NEXT,"pa_stream_get_timing_info");
  const pa_timing_info* value=real_get(stream);
  static atomic_int counts[2];
  static _Thread_local pa_timing_info unavailable;
  const int monitor=pa_stream_get_monitor_stream(stream)!=PA_INVALID_INDEX;
  if (value && atomic_fetch_add(&counts[monitor],1)==15) {
    unavailable=*value;unavailable.read_index_corrupt=1;
    fprintf(stderr,"TIMING_HOLE_INJECTED state=%d device=%u monitor=%d\n",pa_stream_get_state(stream),pa_stream_get_device_index(stream),monitor);
    return &unavailable;
  }
  return value;
}
int pa_stream_peek(pa_stream* stream,const void** data,size_t* bytes) {
  int (*real_peek)(pa_stream*,const void**,size_t*)=dlsym(RTLD_NEXT,"pa_stream_peek");
  const int result=real_peek(stream,data,bytes);
  static atomic_int count=0;
  if (result==0 && *data && *bytes && atomic_fetch_add(&count,1)==19) {
    *data=NULL;
    fprintf(stderr,"MONITOR_HOLE_INJECTED frames=%zu\n",*bytes/8);
  }
  return result;
}
