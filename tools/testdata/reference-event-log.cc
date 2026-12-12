// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Exercise the reference consumer's real Event path with a gated log sink.
#define main media_consumer_main
#include "brave/alloy/guest/media/sdk_consumer.cc"
#undef main

#include <future>
#include <unistd.h>

namespace {
std::mutex sink_mutex;
std::condition_variable sink_changed;
bool sink_released = false;
std::thread::id sink_thread;
std::vector<std::string> lines;

void ReleaseSink() {
  std::lock_guard lock(sink_mutex);
  sink_released = true;
  sink_changed.notify_all();
}

int Fail(std::string_view message) {
  (void)write(STDERR_FILENO, message.data(), message.size());
  return 1;
}
}  // namespace

extern "C" size_t __wrap_fwrite(const void* ptr, size_t size, size_t count, FILE*) {
  std::unique_lock lock(sink_mutex);
  sink_thread = std::this_thread::get_id();
  sink_changed.notify_all();
  sink_changed.wait(lock, [] { return sink_released; });
  lines.emplace_back(static_cast<const char*>(ptr), size * count);
  return count;
}

int main() {
  ReferenceEventLog log(stdout, 4, LogDropReceipt);
  event_log = &log;
  std::jthread pcm([] { Event("pcm-start"); });
  {
    std::unique_lock lock(sink_mutex);
    sink_changed.wait(lock, [] { return sink_thread != std::thread::id{}; });
    if (sink_thread == pcm.get_id()) {
      lock.unlock();
      ReleaseSink();
      return Fail("FAIL: PCM producer itself entered the blocked log sink\n");
    }
  }
  auto media = std::async(std::launch::async, [&] {
    pcm.join();
    Event("pcm");
    std::jthread presentation([] {
      Event("presentation");
      Event("callback");
    });
    presentation.join();
    Event("playback");
    Event("pcm-dropped-1");
    Event("pcm-dropped-2");
  });
  // Watchdog only; the assertion is that media completes before the sink
  // gate is released, independent of either thread's speed.
  const auto progress = media.wait_for(std::chrono::seconds(10));
  ReleaseSink();
  media.get();
  if (progress != std::future_status::ready)
    return Fail("FAIL: media producers could not finish while the sink was blocked\n");
  if (!log.Close(EventLine("finished"))) return Fail("FAIL: log sink failed\n");
  const std::vector<std::string> expected{"pcm-start", "pcm", "presentation", "callback", "playback",
                                          "log-receipt", "finished"};
  if (lines.size() != expected.size()) return Fail("FAIL: wrong retained frame count\n");
  for (size_t i = 0; i < lines.size(); ++i) {
    if (!lines[i].starts_with("GUEST_MEDIA_EVENT {\"event\":\"" + expected[i] + "\",\"thread\":"))
      return Fail("FAIL: retained events not in producer order\n");
  }
  if (!lines[5].ends_with(",\"log_dropped\":2}\n")) return Fail("FAIL: expected exactly two drops\n");
  constexpr std::string_view passed = "PASS: producers advanced, two drops counted, FIFO retained\n";
  (void)write(STDOUT_FILENO, passed.data(), passed.size());
  return 0;
}
