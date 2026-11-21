// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Test-only libc write fault injection in the standalone Player fixture, no engine.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdatomic.h>
#include <stdio.h>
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
