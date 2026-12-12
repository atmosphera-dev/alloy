// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Exercise both of the reference consumer's real event paths with a gated sink.
#define main media_consumer_main
#include "brave/alloy/guest/media/sdk_consumer.cc"
#undef main

#include <future>
#include <filesystem>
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

bool ReadSequences(const std::filesystem::path& path) {
  const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  const size_t size = sizeof(ReferenceReceipts::Header) + 3 * sizeof(ReferenceReceipts::Record);
  void* map = mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
  close(fd);
  if (map == MAP_FAILED) return false;
  const auto* header = static_cast<ReferenceReceipts::Header*>(map);
  auto* records = reinterpret_cast<const ReferenceReceipts::Record*>(header + 1);
  bool exact = header->committed == 3;
  for (size_t i = 0; exact && i < 3; ++i) {
    const auto& row = records[i];
    exact = row.published == i + 1 && row.size <= sizeof(row.payload) &&
        std::string_view(row.payload, row.size) ==
            "{\"event\":\"pcm-sequence\",\"sequence\":" + std::to_string(i + 1) + "}";
  }
  munmap(map, size);
  return exact;
}

bool Exhaustion(const std::filesystem::path& path) {
  ReferenceReceipts tiny;
  if (!tiny.Open(path.c_str(), 1) || !tiny.Post(R"({"event":"pcm-sequence","sequence":1})")) return false;
  const bool rejected = !tiny.Post(R"({"event":"pcm-sequence","sequence":2})");
  return rejected && !tiny.Seal() &&
      std::string_view(ReferenceReceipts::Reason(tiny.failure())) == "receipt capacity exhausted";
}

bool ReceiptCapacityOperands() {
  uint64_t capacity = 0;
  for (auto operand : {"", "0", "-1", "3garbage", "3 4", "18446744073709551616"}) {
    if (ParseReceiptCapacity(operand, capacity) || capacity != 0) return false;
  }
  return ParseReceiptCapacity("3", capacity) && capacity == 3;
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
  if (!ReceiptCapacityOperands()) return Fail("FAIL: malformed receipt capacity accepted\n");
  const char* tmp = getenv("TMPDIR");
  if (!tmp) return Fail("FAIL: set disk-backed TMPDIR\n");
  auto prefix = (std::filesystem::path(tmp) / "test-receipts-XXXXXX").string();
  if (!mkdtemp(prefix.data())) return Fail("FAIL: cannot create receipt scratch\n");
  const auto path = std::filesystem::path(prefix) / "pressure.bin";
  ReferenceReceipts receipts;
  if (!receipts.Open(path.c_str(), 3)) return Fail("FAIL: cannot open grading receipts\n");
  grading_receipts = &receipts;
  ReferenceEventLog log(stdout, 4, LogDropReceipt);
  event_log = &log;
  std::jthread pcm([] { Diagnostic("pcm-start"); });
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
    Diagnostic("pcm");
    std::jthread presentation([] {
      Diagnostic("presentation");
      Diagnostic("callback");
    });
    presentation.join();
    Diagnostic("playback");
    Diagnostic("diagnostic-dropped-1");
    Diagnostic("diagnostic-dropped-2");
    GradingReceipt("pcm-sequence", ",\"sequence\":1");
    GradingReceipt("pcm-sequence", ",\"sequence\":2");
    GradingReceipt("pcm-sequence", ",\"sequence\":3");
  });
  // Watchdog only; the assertion is that media completes before the sink
  // gate is released, independent of either thread's speed.
  const auto progress = media.wait_for(std::chrono::seconds(10));
  const bool exact = progress == std::future_status::ready && ReadSequences(path);
  const auto tiny = std::filesystem::path(prefix) / "capacity.bin";
  const bool exhaustion = Exhaustion(tiny);
  ReleaseSink();
  media.get();
  if (progress != std::future_status::ready)
    return Fail("FAIL: media producers could not finish while the sink was blocked\n");
  if (!log.Close(EventLine("finished"))) return Fail("FAIL: log sink failed\n");
  if (!exact || !receipts.Seal()) return Fail("FAIL: diagnostics pressure hid PCM sequence receipts\n");
  if (!exhaustion) return Fail("FAIL: no explicit receipt capacity exhaustion\n");
  const std::vector<std::string> expected{"pcm-start", "pcm", "presentation", "callback", "playback",
                                          "log-receipt", "finished"};
  if (lines.size() != expected.size()) return Fail("FAIL: wrong retained frame count\n");
  for (size_t i = 0; i < lines.size(); ++i) {
    if (!lines[i].starts_with("GUEST_MEDIA_EVENT {\"event\":\"" + expected[i] + "\",\"thread\":"))
      return Fail("FAIL: retained events not in producer order\n");
  }
  if (!lines[5].ends_with(",\"log_dropped\":2}\n")) return Fail("FAIL: expected exactly two drops\n");
  std::filesystem::remove(path);
  std::filesystem::remove(tiny);
  std::filesystem::remove(prefix);
  constexpr std::string_view passed = "PASS: producers advanced, exact PCM receipts, two drops counted, FIFO retained, receipt capacity exhausted explicitly\n";
  (void)write(STDOUT_FILENO, passed.data(), passed.size());
  return 0;
}
