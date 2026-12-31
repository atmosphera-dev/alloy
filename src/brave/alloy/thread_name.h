// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_THREAD_NAME_H_
#define BRAVE_ALLOY_THREAD_NAME_H_

#include <pthread.h>

#include <cstddef>
#include <string_view>

namespace alloy {
// Alloy's threads in an app's process: without a name of their own, tools show them
// as the app itself. The kernel keeps 15 characters and refuses a longer name.
template <size_t size>
consteval bool IsThreadName(const char (&name)[size]) {
  return size <= 16 && std::string_view(name).starts_with("Alloy");
}
#define ALLOY_NAME_THIS_THREAD(name)                                     \
  do {                                                                   \
    static_assert(alloy::IsThreadName(name));                            \
    pthread_setname_np(pthread_self(), name);                            \
  } while (false)
}  // namespace alloy
#endif  // BRAVE_ALLOY_THREAD_NAME_H_
