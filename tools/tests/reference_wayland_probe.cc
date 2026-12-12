// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Standalone display-consumer proof. Runs only on the assigned cloud guest;
// no browser, CEF, GPU emulation, audio or hardware acceptance is claimed.
#include "brave/alloy/guest/media/reference_wayland.h"
#include <cstdlib>
#include <iostream>
#include <poll.h>
#include <string_view>
#include <time.h>
#include <unistd.h>

namespace {
bool StopPipeClosed() {
  pollfd input{STDIN_FILENO, POLLIN, 0};
  return poll(&input, 1, 0) > 0 && (input.revents & POLLHUP);
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 3 && argc != 4) return 2;
  const uint64_t rate = argc == 4 ? std::strtoul(argv[3], nullptr, 10) : 60;
  if (!rate) return 2;
  auto clock = [] {
    timespec at{}; clock_gettime(CLOCK_MONOTONIC, &at);
    return uint64_t(at.tv_sec) * 1000000 + at.tv_nsec / 1000;
  };
  const auto start = clock();
  const bool supervised = std::string_view(argv[2]) == "until-stdin-closed";
  const auto duration = uint64_t(std::strtoul(argv[2], nullptr, 10)) * 1000000;
  if (!supervised && !duration) return 2;
  uint64_t previous = UINT64_MAX;
  std::shared_ptr<alloy::reference::WindowPicture> picture;
  alloy::reference::WaylandWindow window;
  size_t count = 0;
  auto select = [&](uint64_t target) -> std::shared_ptr<const alloy::reference::WindowPicture> {
    const auto number = (target - start) * rate / 1000000;
    if (number == previous) return picture;
    previous = number;
    auto pixels = std::make_shared<std::vector<uint8_t>>(1920 * 1080 * 4, 0);
    const uint32_t bits = 0xa5000000 | number;
    for (int y = 0; y < 1080; ++y) for (int x = 0; x < 1920; ++x) {
      const size_t at = (size_t(y) * 1920 + x) * 4;
      uint8_t value = y < 8 && x < 256 ? ((bits >> (x / 8)) & 1) * 255 : 60;
      (*pixels)[at] = (*pixels)[at + 1] = (*pixels)[at + 2] = value; (*pixels)[at + 3] = 255;
    }
    picture = std::make_shared<alloy::reference::WindowPicture>();
    picture->width = 1920; picture->height = 1080; picture->stride = 1920 * 4;
    picture->pixels = std::move(pixels); picture->reference_us = start + number * 1000000 / rate;
    picture->ready_app_us = clock();
    picture->next_due_app_us = start + (number + 1) * 1000000 / rate;
    picture->reference_app_us = picture->reference_us;
    picture->fields = ",\"number\":" + std::to_string(number) + ",\"numbered\":true,\"reference_us\":" +
        std::to_string(picture->reference_us) + ",\"reference_app_us\":" + std::to_string(picture->reference_app_us);
    return picture;
  };
  const bool ok = window.Run(argv[1], clock, select,
      [&](const auto&, const auto&) { ++count; },
      [](std::string event, std::string fields) {
        std::cout << "{\"event\":\"" << event << "\"" << fields << "}\n";
       }, [&] { return supervised ? StopPipeClosed() : clock() - start >= duration; });
  std::cout << "PROBE_END " << ok << " " << count << std::endl;
  return ok && count > 0 ? 0 : 1;
}
