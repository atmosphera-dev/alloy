// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/reference_player.h"
#include "brave/alloy/guest/media/reference_playback_queue.h"
#include "brave/alloy/guest/media/reference_player_failure.h"
#include "brave/alloy/guest/media/reference_player_io.h"
#include "brave/alloy/guest/media/reference_timeline.h"
#include "brave/alloy/guest/media/reference_video_pipe.h"
#include "brave/alloy/guest/media/reference_video_geometry.h"
#include "brave/alloy/guest/media/reference_mux.h"
#include "brave/alloy/guest/media/reference_audio_device.h"
#include "brave/alloy/guest/media/reference_audio_rate.h"
#include "brave/alloy/guest/media/reference_picture_admission.h"
#include "brave/alloy/guest/media/reference_readback_destination.h"
#include "brave/alloy/guest/media/reference_readback_order.h"
#include "brave/alloy/guest/media/reference_wayland.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstdlib>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <poll.h>
#include <pulse/error.h>
#include <sstream>
#include <spawn.h>
#include <span>
#include <fcntl.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
extern char** environ;
namespace alloy::reference {
PictureCode Inspect(int width, int height, size_t stride,
                     const std::function<size_t(void*, size_t, size_t)>& read) {
  auto pixel = [&](int x, int y) {
    std::array<uint8_t, 4> value{};
    x = std::clamp(x * width / 1920, 0, width - 1);
    y = std::clamp(y * height / 1080, 0, height - 1);
    read(value.data(), 4, stride * y + x * 4);
    return value;
  };
  uint32_t bits = 0;
  for (int i = 0; i < 32; ++i)
    if (pixel(i * 8 + 4, 4)[1] > 127) bits |= uint32_t{1} << i;
  auto flash = pixel(16, 48), response = pixel(104, 48);
  uint64_t hash = 1469598103934665603ULL;
  // A central video ROI excludes the surrounding player controls/stats panel.
  for (int y = 0; y < 9; ++y) for (int x = 0; x < 16; ++x) {
    auto value = pixel(480 + x * 60, 270 + y * 60);
    for (auto byte : value) hash = (hash ^ byte) * 1099511628211ULL;
  }
  return {(bits >> 24) == 0xa5, bits & 0xffffff,
          flash[0] > 200 && flash[1] > 200 && flash[2] > 200,
          response[0] > 200 && response[1] < 60 && response[2] > 200, hash};
}
PictureCode Inspect(CefRefPtr<AlloyGuestFrame> frame) {
  return Inspect(frame->GetWidth(), frame->GetHeight(), frame->GetStride(),
      [frame](void* out, size_t size, size_t offset) { return frame->ReadPixels(out, size, offset); });
}
PictureCode Inspect(const Picture& picture) {
  return Inspect(picture.GetWidth(), picture.GetHeight(), picture.GetStride(),
      [&picture](void* out, size_t size, size_t offset) { return picture.ReadPixels(out, size, offset); });
}
std::string PictureCodeFields(const PictureCode& code) {
  return ",\"numbered\":" + std::string(code.valid ? "true" : "false") + ",\"number\":" + std::to_string(code.number) +
      ",\"content_hash\":" + std::to_string(code.content_hash) + ",\"flash\":" + (code.flash ? "true" : "false") +
      ",\"response\":" + (code.response ? "true" : "false");
}
namespace {
std::shared_ptr<const WindowGpuPicture> NativeGpu(CefRefPtr<AlloyGuestFrame> frame) {
  auto buffer = frame->GetGpuBuffer();
  if (!buffer || buffer->GetDrmFormat() != 0x34325241 || !buffer->GetPlaneCount() || buffer->GetPlaneCount() > 4)
    return nullptr;
  auto picture = std::make_shared<WindowGpuPicture>();
  picture->format = buffer->GetDrmFormat(); picture->modifier = buffer->GetModifier();
  picture->acquire_fence = buffer->CopyAcquireFence();
  if (picture->acquire_fence < 0) return nullptr;
  for (size_t i = 0; i < buffer->GetPlaneCount(); ++i) {
    const int fd = buffer->CopyPlaneHandle(i);
    const auto offset = buffer->GetPlaneOffset(i), stride = uint64_t(buffer->GetPlaneStride(i));
    if (fd < 0 || !stride || offset > UINT32_MAX) { if (fd >= 0) close(fd); return nullptr; }
    picture->planes.push_back({fd, static_cast<uint32_t>(stride), static_cast<uint32_t>(offset)});
  }
  picture->release = [buffer](int fence) { return buffer->AddReleaseFence(fence); };
  return picture;
}
bool Write(int fd, const void* data, size_t bytes) {
  auto* p = static_cast<const char*>(data);
  while (bytes) {
    ssize_t n = write(fd, p, bytes);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    p += n; bytes -= n;
  }
  return true;
}
std::vector<float> Interleaved(CefRefPtr<AlloyGuestAudioPacket> packet) {
  std::vector<float> planar(packet->GetByteSize() / sizeof(float)), output(planar.size());
  if (packet->ReadSamples(planar.data(), packet->GetByteSize(), 0) != packet->GetByteSize()) return {};
  const int frames = packet->GetFrames(), channels = packet->GetChannels();
  for (int f = 0; f < frames; ++f)
    for (int c = 0; c < channels; ++c)
      output[f * channels + c] = planar[c * frames + f];
  return output;
}
pid_t Spawn(std::vector<std::string> args, int input, const std::string& log) {
  int fd = open(log.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd < 0) return -1;
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, fd, STDERR_FILENO);
  posix_spawn_file_actions_adddup2(&actions, fd, STDOUT_FILENO);
  if (input >= 0) posix_spawn_file_actions_adddup2(&actions, input, STDIN_FILENO);
  std::vector<char*> argv;
  for (auto& arg : args) argv.push_back(arg.data());
  argv.push_back(nullptr);
  pid_t pid = -1;
  int error = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions); close(fd);
  return error ? -1 : pid;
}
bool Wait(pid_t pid) {
  int status = 0;
  if (pid < 0) return false;
  while (waitpid(pid, &status, 0) < 0) { if (errno != EINTR) return false; }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
// The default page writes its pointer-down ordinal and coordinates in three
// opaque pixels. Decode only the immutable frame, never a live DOM query.
uint64_t ClickMarker(const Picture& picture) {
  uint8_t pixel[3][4]{};
  const double scale = picture.geometry ? picture.geometry->scale : 1;
  if (picture.GetWidth() < 24 * scale || picture.GetHeight() < 4 * scale) return 1;
  for (int i = 0; i < 3; ++i)
    if (picture.ReadPixels(pixel[i], 4,
          size_t(2 * scale) * picture.GetStride() + size_t((i * 8 + 4) * scale) * 4) != 4) return 1;
  if (pixel[0][0] != 61 || pixel[0][1] != 117 || pixel[0][2] != 181) return 1;
  return (1ULL << 48) | (uint64_t(pixel[2][0]) << 40) | (uint64_t(pixel[2][1]) << 32) |
      (uint64_t(pixel[2][2]) << 24) | (uint64_t(pixel[1][0]) << 16) |
      (uint64_t(pixel[1][1]) << 8) | uint64_t(pixel[1][2]);
}
}
class Player::State {
 public:
  explicit State(WindowGpuRetirements* failed_gpu) : window_(failed_gpu) {}
  bool Start(std::string root, std::function<uint64_t()> clock, Report report,
             bool wayland_window, Timing timing, std::shared_ptr<InteractiveWindow> interactive,
             WaylandWindow::Resize resize, bool display_only, Report receipt) {
    if (started_ || (display_only && (!wayland_window || interactive)) || !CreateOutputDirectory(root)) return false;
    root_ = std::move(root); now_ = std::move(clock); report_ = std::move(report);
    receipt_ = std::move(receipt);
    timing_ = std::move(timing);
    wayland_window_ = wayland_window;
    interactive_ = std::move(interactive);
    display_only_ = display_only;
    resize_ = std::move(resize);
    if (interactive_) {
      started_ = true;
      playback_thread_ = std::thread([this] { Playback(); });
      renderer_thread_ = std::thread([this] { RenderWindow(); });
      if (interactive_->local_page) readback_thread_ = std::thread([this] { InspectReadbacks(); });
      std::unique_lock lock(mutex_);
      cv_.wait(lock, [this] { return playback_prepared_ || failed_; });
      return playback_prepared_ && !failed_;
    }
    presented_.open(root_ + "/presented.jsonl");
    if (!display_only_) recorded_.open(root_ + "/recorded.jsonl");
    playback_.open(root_ + "/playback.jsonl"); monitor_.open(root_ + "/monitor.jsonl");
    monitor_pcm_.open(root_ + "/monitor.f32", std::ios::binary);
    if (!display_only_) audio_.open(root_ + "/audio.f32", std::ios::binary);
    if (!presented_ || !playback_ || !monitor_ || !monitor_pcm_ ||
        (!display_only_ && (!recorded_ || !audio_))) return false;
    started_ = true;
    playback_thread_ = std::thread([this] { Playback(); });
    monitor_thread_ = std::thread([this] { Monitor(); });
    if (!display_only_) audio_thread_ = std::thread([this] { RecordAudio(); });
    renderer_thread_ = std::thread([this] { Render(); });
    if (!display_only_) {
      readback_submit_thread_ = std::thread([this] { SubmitReadbacks(); });
      readback_thread_ = std::thread([this] { CompleteReadbacks(); });
      recorder_thread_ = std::thread([this] { RecordVideo(); });
    }
    // Player publishes this State only after Start returns. Do not admit PCM
    // while the native device is still starting: a blocking first device write
    // otherwise creates a permanent FIFO delay at equal producer/device rates.
    std::unique_lock lock(mutex_);
    cv_.wait(lock, [this] { return (playback_prepared_ && monitor_prepared_) || failed_; });
    return playback_prepared_ && monitor_prepared_ && !failed_;
  }
  void Picture(const alloy::reference::Picture& picture) {
    if (!started_ || stopping_ || picture.frame->GetSurface()) return;
    if (!picture.HasReferenceTime()) { Fail("missing-frame-reference"); return; }
    bool gap = false, readback_gap = false;
    {
      std::lock_guard lock(mutex_);
      if (stopping_) return;  // Readback may already have drained the queue.
      auto ready = std::make_shared<alloy::reference::Picture>(picture);
      PictureAdmission::Decision admission{true, false, false};
      if (!interactive_ && !display_only_) {
        const bool needs_readback = !ready->pixels && ready->gpu_reader;
        admission = picture_admission_.AdmitPicture(needs_readback);
        if (!admission.record) { ++video_gaps_; gap = true; }
        readback_gap = needs_readback && !admission.readback;
        if (readback_gap && ready->identity)
          ready->identity->Publish(",\"identity_missing\":true");
      }
      timing_document_ = picture.GetDocumentId(); timing_geometry_ = picture.GetGeneration();
      ready->ready_app_us = now_();
      if (timing_) {
        if (auto gpu = picture.frame->GetGpuBuffer()) {
          const int fence = gpu->CopyAcquireFence();
          if (fence >= 0) {
            pollfd descriptor{fence, POLLIN, 0};
            if (poll(&descriptor, 1, 0) > 0 && (descriptor.revents & POLLIN))
              ready->acquire_ready_app_us = now_();
            close(fence);
          }
        }
      }
      if (interactive_ && interactive_->local_page && ready->ready_app_us <= interactive_->inspect_until) {
        if (ready->gpu_reader && readback_frames_.size() < 3) {
          ready->click_marker = std::make_shared<std::atomic<uint64_t>>(0);
          readback_frames_.push_back({ready, nullptr});
        } else if (!ready->gpu_reader) {
          ready->click_marker = std::make_shared<std::atomic<uint64_t>>(ClickMarker(*ready));
        }
      }
      if (admission.display) display_frames_.push_back(ready);
      // Source-latch backpressure cannot pin every engine credit when a window
      // is hidden. Wayland retains pictures with future deadlines; the
      // virtual framebuffer publishes the latest completed app admission.
      const auto due = clock_ready_ ? PresentationReference(now_(), offset_, 0) : 0;
      while (display_frames_.size() > 1 &&
             (!wayland_window_ || display_frames_[1]->GetReferenceTimeUs() <= due)) {
        display_frames_.pop_front(); ++display_retired_pictures_;
      }
      // Reserve a FIFO position before asynchronous staging. Completed
      // recorder slots hold snapshots, so encoder lag does not pin engine leases.
      auto slot = admission.record ? record_frames_.Reserve() : nullptr;
      if (receipt_ && !display_only_ && !interactive_)
        receipt_("recorder-admission", ",\"kind\":\"video\",\"sequence\":" +
            std::to_string(picture.frame->GetSequence()) + ",\"reference_us\":" +
            std::to_string(picture.GetReferenceTimeUs()) + ",\"app_us\":" +
            std::to_string(ready->ready_app_us) + ",\"admitted\":" + (slot ? "true" : "false"));
      if (admission.readback) readback_frames_.push_back({std::move(ready), std::move(slot)});
      else if (slot) record_frames_.Complete(slot, std::move(ready));
    }
    if (gap) report_("recorder-gap", readback_gap ? ",\"kind\":\"video\",\"reason\":\"readback-capacity\"" :
        ",\"kind\":\"video\"");
    cv_.notify_all();
    window_.Wake();
  }
  void Audio(CefRefPtr<AlloyGuestAudioPacket> packet) {
    if (!started_ || stopping_) return;
    if (packet->GetSampleRate() != 48000 || packet->GetChannels() != 2) {
      Fail("reference-device-format"); return;
    }
    const auto arrival_us = now_();
    const bool recording = !interactive_ && !display_only_;
    bool gap = false;
    {
      std::scoped_lock lock(queue_locks_.PlaybackMutex(), queue_locks_.RecorderAudioMutex());
      if (stopping_) return;
      if (!audio_base_) {
        audio_base_ = packet->GetReferenceTimeUs();
        audio_admission_base_ = arrival_us;
      }
      if (!output_lost_) play_audio_.push_back({packet, arrival_us});
      if (recording) {
        if (record_audio_.size() < 32) record_audio_.push_back(packet);
        else { ++audio_gaps_; gap = true; }
      }
    }
    playback_cv_.notify_one();
    if (recording) record_audio_cv_.notify_one();
    if (recording && receipt_) receipt_("recorder-admission", ",\"kind\":\"audio\",\"sequence\":" +
        std::to_string(packet->GetSequence()) + ",\"generation\":" +
        std::to_string(packet->GetGeneration()) + ",\"app_us\":" + std::to_string(arrival_us) +
        ",\"frames\":" + std::to_string(packet->GetFrames()) + ",\"admitted\":" + (gap ? "false" : "true"));
    if (gap) report_("recorder-gap", ",\"kind\":\"audio\"");
  }
  void Clock(int64_t offset, uint64_t uncertainty, uint64_t generation) {
    if (!generation) return;
    {
      std::lock_guard lock(queue_locks_.PlaybackMutex());
      playback_offset_ = offset;
    }
    PresentationTiming clear;
    {
      std::lock_guard lock(mutex_);
      if (clock_generation_ && generation != clock_generation_) clear = ClearTiming();
      clock_generation_ = generation;
      offset_ = offset; uncertainty_ = uncertainty; clock_ready_ = true;
    }
    if (timing_ && clear.document) timing_(clear);
    cv_.notify_all();
    window_.Wake();
  }
  void SourceState(const std::string& state) {
    std::lock_guard lock(queue_locks_.PlaybackMutex());
    bool stopped = source_stopped_;
    if (state == "stopped" || state == "error") stopped = true;
    else if (state == "started") stopped = false;
    if (stopped != source_stopped_) { source_stopped_ = stopped; ++source_state_epoch_; }
    playback_cv_.notify_one();
  }
  void RecorderDelay(unsigned value) { recorder_delay_.store(value); }
  bool StallLiveIntakeForTest(unsigned milliseconds) {
    std::lock_guard lock(queue_locks_.PlaybackMutex());
    if (stopping_ || failed_ || output_lost_ || live_intake_stall_) return false;
    live_intake_stall_ = milliseconds;
    playback_cv_.notify_one();
    return true;
  }
  bool Finish() {
    if (!started_) return false;
    { std::lock_guard lock(mutex_); stopping_ = true; }
    output_.BeginShutdown();
    WakeAudioQueuesAfterTerminalState();
    cv_.notify_all(); window_.Wake();
    if (interactive_) {
      playback_thread_.join(); renderer_thread_.join();
      if (readback_thread_.joinable()) readback_thread_.join();
      WriteLiveAudioSheds();
      started_ = false;
      return !failed_ && !output_lost_;
    }
    playback_thread_.join(); monitor_thread_.join();
    if (!display_only_) audio_thread_.join();
    renderer_thread_.join();
    if (!window_.WriteLog()) Fail("display-evidence-write");
    if (!display_only_) {
      readback_submit_thread_.join(); readback_thread_.join(); recorder_thread_.join();
    }
    WritePlaybackObservations();
    WriteAudioObservations();
    WriteLiveAudioSheds();
    PublishNativePresentations(true);
    for (const auto& observation : native_presentations_)
      presented_ << '{' << NativePresentationFields(observation, observation.picture.Fields()).substr(1) << "}\n";
    native_presentations_.clear();
    WriteVirtualPresentations();
    const bool encoded = !display_only_ && FinishVideoEncoding();
    presented_.close();
    if (!presented_) Fail("presented-evidence-write");
    if (!display_only_) recorded_.close();
    if (!ClosePlaybackEvidence(playback_)) Fail("playback-evidence-write");
    monitor_.close();
    if (!display_only_) audio_.close();
    monitor_pcm_.close();
    bool muxed = false;
    if (encoded && audio_samples_ && video_frames_) {
      muxed = Wait(Spawn(RecordingMuxArguments(root_, video_base_, audio_admission_base_),
                         -1, root_ + "/muxer.log"));
    }
    std::ostringstream result;
    result << ",\"encoded\":" << (encoded ? "true" : "false") << ",\"muxed\":" << (muxed ? "true" : "false")
           << ",\"audio_frames\":" << audio_samples_ << ",\"video_frames\":" << video_frames_
           << ",\"video_gaps\":" << video_gaps_ << ",\"audio_gaps\":" << audio_gaps_
           << ",\"audio_base_us\":" << audio_base_ << ",\"presentation_delay_us\":0"
           << ",\"audio_admission_base_us\":" << audio_admission_base_
           << ",\"video_base_us\":" << video_base_
            << ",\"audio_delay_us\":0"
           << ",\"picture_latency_us\":" << picture_latency_.delay_us()
           << ",\"picture_latency_observations\":" << picture_latency_.observations()
           << ",\"late_picture_arrivals\":" << picture_latency_.late_arrivals()
           << ",\"source_audio_frames\":" << source_audio_frames_ << ",\"timestamp_gap_frames\":" << timestamp_gap_frames_
             << ",\"playback_source_audio_frames\":" << playback_source_audio_frames_
             << ",\"playback_live_shed_frames\":" << playback_live_shed_frames_
              << ",\"playback_device_starts\":" << playback_device_starts_
              << ",\"playback_stream_starvations\":" << playback_stream_starvations_
              << ",\"display_retired_pictures\":" << display_retired_pictures_
              << ",\"readback_peak_in_flight\":" << readback_peak_in_flight_
            << ",\"output_lost\":" << (output_lost_ ? "true" : "false")
           << ",\"failed\":" << (failed_ ? "true" : "false");
    const auto fields = result.str();
    if (receipt_) receipt_("player-result", fields);
    std::ofstream(root_ + "/result.json") << '{' << fields.substr(1) << "}\n";
    started_ = false;
    return (display_only_ ? !output_lost_ : encoded && muxed) && !failed_;
  }
  ~State() { if (started_) Finish(); }
 private:
  struct LiveAudioShed;

  void WakeAudioQueuesAfterTerminalState() {
    // stopping_/failed_ are published under the state lock. Pair with each
    // audio wait's predicate check without co-owning the display/video lock.
    { std::lock_guard lock(queue_locks_.PlaybackMutex()); }
    playback_cv_.notify_one();
    { std::lock_guard lock(queue_locks_.RecorderAudioMutex()); }
    record_audio_cv_.notify_one();
  }

  void Fail(const char* reason) {
    if (PublishPlayerFailure(mutex_, cv_, failed_)) {
      WakeAudioQueuesAfterTerminalState();
      report_("player-error", ",\"reason\":\"" + std::string(reason) + "\"");
    }
  }
  // Caller holds mutex_. A clear retires the old epoch; new observations always
  // use its successor. It contains copied identity only, never a picture lease.
  PresentationTiming ClearTiming() {
    PresentationTiming sample;
    sample.document = timing_document_; sample.generation = timing_geometry_;
    sample.epoch = timing_epoch_++;
    return sample;
  }
  static std::string PlaybackSink() {
    const char* selected = getenv("PULSE_SINK");
    return selected && *selected ? selected : "alloy_app";
  }
  static std::string AudioObservationFields(const AudioDevice::Observation& value, const char* channel) {
    const char* status = value.status == AudioDevice::Status::kReady ? "ready" :
        value.status == AudioDevice::Status::kTimingUnavailable ? "timing-unavailable" :
        value.status == AudioDevice::Status::kOutputGone ? "output-gone" : "failure";
    std::ostringstream fields;
    fields << ",\"channel\":\"" << channel << "\",\"status\":\"" << status << "\",\"app_us\":" << value.app_us
        << ",\"operation\":\"" << value.operation << "\",\"error\":" << value.error
        << ",\"context_state\":" << value.context_state << ",\"stream_state\":" << value.stream_state
        << ",\"device\":" << value.device << ",\"suspended\":" << value.suspended
        << ",\"read_corrupt\":" << (value.read_corrupt ? "true" : "false")
        << ",\"write_corrupt\":" << (value.write_corrupt ? "true" : "false");
    return fields.str();
  }
  bool AudioObservation(const AudioDevice::Observation& value, bool monitor) {
    auto& observations = monitor ? monitor_clock_ : playback_clock_;
    auto& previous = monitor ? last_monitor_clock_ : last_playback_clock_;
    if (!interactive_ && value.status != previous.status) {
      auto emit = [&](const AudioDevice::Observation& row) {
        if (receipt_) receipt_("audio-observation", AudioObservationFields(row, monitor ? "monitor" : "playback"));
        observations.push_back(row);
      };
      if (previous.app_us && previous.status == AudioDevice::Status::kReady) emit(previous);
      emit(value);
    }
    previous = value;
    if (value.status == AudioDevice::Status::kOutputGone) {
      std::deque<PlayPacket> retired;
      bool first_loss;
      {
        std::lock_guard lock(queue_locks_.PlaybackMutex());
        first_loss = AbandonPlayback(output_lost_, play_audio_, retired);
      }
      playback_cv_.notify_one();
      retired.clear();
      if (first_loss)
        report_("output-unavailable", ",\"app_us\":" + std::to_string(value.app_us) +
            ",\"operation\":\"" + value.operation + "\",\"error\":" + std::to_string(value.error));
      cv_.notify_all();
      return false;
    }
    if (value.status == AudioDevice::Status::kFailure) { Fail("audio-device-failure"); return false; }
    return true;
  }
  void WriteAudioObservations() {
    std::ofstream log(root_ + "/audio-observations.jsonl");
    auto write = [&](const auto& observations, const char* channel) {
      for (const auto& value : observations)
        log << '{' << AudioObservationFields(value, channel).substr(1) << "}\n";
    };
    write(playback_clock_, "playback"); write(monitor_clock_, "monitor");
    log.close();
    if (!log) Fail("audio-observation-write");
  }
  // Callers hold the playback lock. Neither depth measurement nor cuts cross a source
  // discontinuity or count any samples submitted to Pulse.
  size_t LiveAudioDepth(uint64_t generation) const {
    LiveAudioRun run(generation);
    for (const auto& queued : play_audio_) {
      const auto& packet = queued.packet;
      const int frames = packet->GetFrames();
      if (frames <= 0 || !run.Include(packet->GetGeneration(), packet->GetFirstSample(), packet->GetReferenceTimeUs(),
                                      frames, packet->GetGapTimeUs())) break;
    }
    return run.frames();
  }
  // Only the live queue is edited. Return the frame offset of the retained head.
  size_t ShedLiveAudio(LiveAudioBacklog::Cut cut, LiveAudioShed& shed,
                       std::vector<CefRefPtr<AlloyGuestAudioPacket>>& retired) {
    shed.start = play_audio_.front().packet->GetReferenceTimeUs();
    size_t remaining = cut.frames;
    while (remaining) {
      auto& front = play_audio_.front().packet;
      const size_t frames = front->GetFrames();
      shed.end = AudioFrameReference(front->GetReferenceTimeUs(), std::min(frames, remaining));
      if (remaining < frames) break;
      remaining -= frames;
      retired.push_back(std::move(front));
      play_audio_.pop_front();
    }
    shed.retained = AudioFrameReference(play_audio_.front().packet->GetReferenceTimeUs(), remaining);
    return remaining;
  }
  void WriteLiveAudioSheds() {
    // Finish owns reporting, after the writer has stopped, even for a window
    // without recording. Keep the same structured event in the proof file.
    std::ofstream log(root_ + "/live-audio-shed.jsonl");
    for (const auto& row : live_audio_sheds_) {
      if (receipt_) receipt_("playback-shed", ",\"app_us\":" + std::to_string(row.app_us) +
          ",\"generation\":" + std::to_string(row.generation) + ",\"omitted_reference_start_us\":" +
          std::to_string(row.start) + ",\"first_retained_reference_us\":" + std::to_string(row.retained) +
          ",\"shed_frames\":" + std::to_string(row.frames));
      std::ostringstream fields;
      fields << ",\"app_us\":" << row.app_us;
      if (row.underflow) fields << ",\"underflow_app_us\":" << row.underflow->app_us
                               << ",\"underflow_index\":" << row.underflow->index;
      fields << ",\"generation\":" << row.generation
             << ",\"requested_shed_frames\":" << row.requested << ",\"shed_frames\":" << row.frames
             << ",\"queue_frames_before\":" << row.before
             << ",\"queue_frames_after\":" << row.after << ",\"omitted_reference_start_us\":" << row.start
             << ",\"omitted_reference_end_us\":" << row.end << ",\"first_retained_reference_us\":" << row.retained
              << ",\"playback_source_audio_frames\":" << row.submitted << ",\"playback_live_shed_frames\":" << row.total
             << ",\"setpoint_us_before\":" << row.setpoint_before << ",\"setpoint_us_after\":" << row.setpoint_after
              << ",\"projected_latency_us_before\":" << row.projected_before
              << ",\"projected_latency_us_after\":" << row.projected_after
              << ",\"sink_queue_frames\":" << row.sink_frames << ",\"resampler_ratio\":" << row.ratio;
      const auto suffix = fields.str();
      log << "{\"event\":\"live-audio-shed\"" << suffix << "}\n";
      report_("live-audio-shed", suffix);
    }
    log.close();
    if (!log) Fail("live-audio-shed-write");
  }
  void Playback() {
    LiveAudioRate rate;
    const auto sink = PlaybackSink();
    const bool opened = output_.Open(getenv("PULSE_SERVER"), sink.c_str(), now_);
    auto* device = opened ? &output_ : nullptr;
    if (!device) Fail("private-audio-device-open");
    if (device) {
      // Prime exactly the configured 20 ms prebuffer, then observe actual
      // consumption, not mere acceptance into the server's stream queue.
      // This is before source admission; no source samples are thrown away.
      std::array<float, 1920> silence{};
      if (!device->Write(silence.data(), sizeof(silence)) || !device->Drain()) {
        Fail("audio-device-prepare");
      } else {
        auto route = device->route();
        rate.SetRoute({route->sink_name, 48000, 2, PA_SAMPLE_FLOAT32LE});
        { std::lock_guard lock(mutex_); playback_route_ = std::move(route); playback_prepared_ = true; }
        cv_.notify_all();
      }
    }
    uint64_t generation = 0, source_epoch = 0, end = 0;
    LiveAudioBoundary next_source{};
    std::optional<std::array<float, 2>> submitted_tail;
    LiveAudioSplice splice;
    LiveAudioBacklog backlog;
    LiveAudioRecovery recovery;
    while (device && !failed_ && !output_lost_) {
      CefRefPtr<AlloyGuestAudioPacket> packet;
      std::vector<CefRefPtr<AlloyGuestAudioPacket>> retired;
      bool silence = false, live = false, reset = false;
      bool source_lifetime_changed = false;
      uint64_t arrival = 0, dequeued = 0;
      size_t queued_packets = 0, skip_frames = 0;
      std::optional<int64_t> session_offset;
      std::optional<AudioDevice::Timing> before;
      std::optional<LiveAudioUnderflow::Event> underflow;
      uint64_t wait_started = 0, before_observe_done = 0;
      LiveAudioShed shed{};
      {
        std::unique_lock lock(queue_locks_.PlaybackMutex());
        playback_cv_.wait_for(lock, std::chrono::milliseconds(10), [this] {
          return stopping_ || failed_ || output_lost_ || live_intake_stall_ || !play_audio_.empty();
        });
        WaitForTestIntakeStall(lock);
        if (output_lost_) break;
        if (!play_audio_.empty()) {
          // Measure the actual next write boundary before choosing what PCM
          // to retain. The Pulse lock must not serialize audio admission.
          lock.unlock();
          wait_started = now_();
          const auto observation = device->Observe(now_, device->HasLiveUnderflow());
          before_observe_done = now_();
          if (!AudioObservation(observation, false)) break;
          before = observation.timing;
          underflow = observation.live_underflow;
          lock.lock();
          if (failed_ || output_lost_) break;
          if (live_intake_stall_ && !stopping_) continue;  // Pause before admitting the next live write.
        }
        if (!play_audio_.empty()) {
          auto* const head = play_audio_.front().packet.get();
          source_lifetime_changed = !generation || source_epoch != source_state_epoch_;
          const bool same_lifetime = !source_lifetime_changed && generation == head->GetGeneration() &&
              next_source.Continues(head->GetFirstSample(), head->GetReferenceTimeUs(), head->GetGapTimeUs());
          live = !source_stopped_ && !stopping_;
          reset = !same_lifetime || !live;
          session_offset = playback_offset_;
          if (!reset && session_offset && before && rate.setpoint_us() && submitted_tail) {
            const auto projected = LiveAudioBacklog::ProjectedLatency(before->app_us, *session_offset,
                before->latency_us, head->GetReferenceTimeUs());
            // Walking the queue is only needed while it is old enough to cut.
            const size_t ready_frames = projected > *rate.setpoint_us() + 50'000 ? LiveAudioDepth(generation) : 0;
            if (const auto cut = backlog.Excess(before->app_us, rate.setpoint_us(), projected, ready_frames)) {
              shed.app_us = before->app_us;
              shed.generation = generation;
              shed.requested = cut->requested_frames;
              shed.frames = cut->frames;
              shed.before = ready_frames;
              shed.after = ready_frames - cut->frames;
              shed.projected_before = projected;
              skip_frames = ShedLiveAudio(*cut, shed, retired);
            }
          } else backlog.Reset();
          source_epoch = source_state_epoch_;
          packet = play_audio_.front().packet; arrival = play_audio_.front().arrival_us;
          play_audio_.pop_front(); queued_packets = play_audio_.size(); dequeued = now_();
        }
        else if (stopping_ || failed_) break;
        else if (source_stopped_ && end) { backlog.Reset(); silence = true; }
        else { backlog.Reset(); continue; }
      }
      retired.clear();  // Release shed live leases outside the playback lock.
      if (shed.frames) {
        splice.Begin(*submitted_tail);
        playback_live_shed_frames_ += shed.frames;
        shed.underflow = underflow;
        shed.submitted = playback_source_audio_frames_;
        shed.total = playback_live_shed_frames_;
        shed.setpoint_before = shed.setpoint_after = *rate.setpoint_us();
        shed.projected_after = LiveAudioBacklog::ProjectedLatency(
            before->app_us, *session_offset, before->latency_us, shed.retained);
        shed.sink_frames = std::max<int64_t>(0, before->latency_us) * LiveAudioRate::kFramesPerUs;
        shed.ratio = 1;
        live_audio_sheds_.push_back(shed);
      }
      if (reset || silence) { submitted_tail.reset(); splice.Reset(); }
      if (reset || silence || shed.frames) rate.ResetSource();
      std::vector<float> samples = packet ? Interleaved(packet) : std::vector<float>(960, 0);
      if (samples.size() <= 2 * skip_frames) { Fail("audio-copy"); break; }
      if (packet && generation && generation != packet->GetGeneration()) {
        if (!device->Drain()) { Fail("audio-generation-drain"); break; }
        const auto observation = device->Observe(now_);
        if (!AudioObservation(observation, false)) break;
        before = observation.timing;
      } else if (ShouldResetLiveUnderflow(live, source_lifetime_changed)) {
        device->ResetLiveUnderflow();
      }
      if (packet) generation = packet->GetGeneration();
      const auto reference = packet ? AudioFrameReference(packet->GetReferenceTimeUs(), skip_frames) : 0;
      auto* pcm = samples.data() + 2 * skip_frames;
      size_t count = samples.size() - 2 * skip_frames;
      const size_t source_frames = count / 2;
      if (!wait_started) wait_started = now_();
      if (before) recovery.ObservePlaying(before->playing);
      // Keep native stop evidence when available, not as permission to cut.
      if (underflow) {
        device->CompleteLiveUnderflow(underflow->index);
        rate.ResetPlayhead();
      }
      if (failed_ || output_lost_) break;
      LiveAudioRate::Resampled converted;
      if (live) {
        const double step = session_offset && before && before->playing ?
            rate.MatchPlayout(before->position_us * LiveAudioRate::kFramesPerUs, before->app_us, *session_offset) : 1;
        converted = rate.Convert(std::span<const float>(pcm, count), step);
        if (!converted.pcm.empty()) {
          pcm = converted.pcm.data(); count = converted.pcm.size();
        } else {
          rate.ResetSource();  // Do not consume a one-frame packet without writing it.
          converted = {};  // The submitted fallback is the unchanged PCM.
        }
        splice.Apply(pcm, count / 2);
      }
      if (shed.frames) {
        live_audio_sheds_.back().setpoint_after = *rate.setpoint_us();
        live_audio_sheds_.back().ratio = converted.source_step;
      }
      const auto write_started = now_();
      size_t submitted = 0;
      const bool written = device->Write(pcm, count * sizeof(float), live, &submitted);
      const auto write_done = now_();
      const size_t submitted_source = packet ? source_frames * submitted / (count * sizeof(float)) : 0;
      playback_source_audio_frames_ += submitted_source;
      if (receipt_ && submitted) receipt_("pcm-submission", ",\"app_us\":" + std::to_string(write_done) +
          ",\"generation\":" + std::to_string(generation) + ",\"reference_us\":" + std::to_string(reference) +
          ",\"sequence\":" + std::to_string(packet ? packet->GetSequence() : 0) +
          ",\"source_frames\":" + std::to_string(submitted_source) +
          ",\"device_frames\":" + std::to_string(submitted / (2 * sizeof(float))));
      if (!written) {
        if (AudioObservation(device->Health(now_, "write"), false)) Fail("audio-write");
        break;
      }
      if (live) submitted_tail = std::array<float, 2>{pcm[count - 2], pcm[count - 1]};
      const auto after_observe_started = now_();
      auto observation = device->Observe(now_);
      const auto after_observe_done = now_();
      if (!AudioObservation(observation, false)) break;
      auto after = observation.timing;
      constexpr int64_t kFrameBytes = 2 * sizeof(float);
      if (live && before && after && before->write_index % kFrameBytes == 0 &&
          after->write_index - before->write_index == static_cast<int64_t>(submitted)) {
        rate.Submitted(before->write_index / kFrameBytes, submitted / kFrameBytes, reference,
                       converted.first_source_frame, converted.source_step);
      }
      const bool triggered = after && recovery.ShouldTrigger(after->playing, after->read_index,
          after->write_index, after->last_live_underflow ?
              std::optional{after->last_live_underflow->index} : std::nullopt);
      uint64_t trigger_started = 0, trigger_done = 0;
      if (triggered) {
        // Pulse's own state reports data waiting for prebuffer after a stop.
        // Trigger consumption without changing attributes, positions or samples.
        trigger_started = now_();
        const bool started = device->StartQueued();
        trigger_done = now_();
        if (!started) {
          if (AudioObservation(device->Health(now_, "start"), false)) Fail("audio-device-start");
          break;
        }
        ++playback_device_starts_;
        rate.ResetPlayhead();
        observation = device->Observe(now_);
        if (!AudioObservation(observation, false)) break;
        after = observation.timing;
        if (after) recovery.ObservePlaying(after->playing);
      }
      const auto latency = after ? std::max<int64_t>(0, after->latency_us) : 0;
      end = packet ? AudioFrameReference(packet->GetReferenceTimeUs(), packet->GetFrames()) : end + 10000;
      if (packet) next_source = {packet->GetFirstSample() + packet->GetFrames(), end};
      const auto at = now_();
      // Evidence must not perform formatting or filesystem I/O on the device
      // deadline. Keep values only, with no packet leases; serialize after the
      // native stream has drained, like deferred native presentation identity.
      if (!interactive_) playback_observations_.push_back({at, end, static_cast<uint64_t>(latency), arrival, dequeued,
          wait_started, before_observe_done, write_started, write_done, after_observe_started, after_observe_done,
          trigger_started, trigger_done, queued_packets, silence, triggered,
           packet ? packet->GetSequence() : 0, reference, before, after, rate.setpoint_us()});
      cv_.notify_all();
    }
    if (device && !failed_ && !output_lost_ && !device->Drain()) {
      if (AudioObservation(device->Health(now_, "drain"), false)) Fail("audio-final-drain");
    }
    if (device) playback_stream_starvations_ = device->LiveUnderflowCount();
    playback_done_ = true;
  }
  void WaitForTestIntakeStall(std::unique_lock<std::mutex>& lock) {
    if (!live_intake_stall_ || stopping_ || failed_ || output_lost_) return;
    const unsigned requested = live_intake_stall_;
    const auto start = now_();
    // Pause only the app's live admission boundary. The SDK continues to
    // deliver PCM; the independent recorder receives it without the pause.
    const bool interrupted = playback_cv_.wait_for(lock, std::chrono::milliseconds(requested), [this] {
      return stopping_ || failed_ || output_lost_;
    });
    const auto end = now_();
    const size_t ready = play_audio_.size();
    live_intake_stall_ = 0;
    lock.unlock();
    report_("test-live-intake-stall", ",\"start_app_us\":" + std::to_string(start) +
        ",\"end_app_us\":" + std::to_string(end) + ",\"requested_ms\":" + std::to_string(requested) +
        ",\"queued_packets\":" + std::to_string(ready) + ",\"interrupted\":" + (interrupted ? "true" : "false"));
    lock.lock();
  }
  void WritePlaybackObservations() {
    for (const auto& row : playback_observations_) {
      playback_ << "{\"app_us\":" << row.app_us << ",\"source_end_us\":" << row.source_end_us
                << ",\"device_latency_us\":" << (row.after ? std::to_string(row.device_latency_us) : "null")
                << ",\"timing_valid\":" << (row.before && row.after ? "true" : "false")
                << ",\"silence\":" << (row.silence ? "true" : "false")
                << ",\"arrival_us\":" << row.arrival_us << ",\"dequeued_us\":" << row.dequeued_us
                << ",\"wait_started_us\":" << row.wait_started_us
                << ",\"before_observe_done_us\":" << row.before_observe_done_us
                << ",\"write_started_us\":" << row.write_started_us << ",\"write_done_us\":" << row.write_done_us
                << ",\"after_observe_started_us\":" << row.after_observe_started_us
                << ",\"after_observe_done_us\":" << row.after_observe_done_us
                << ",\"trigger_started_us\":" << row.trigger_started_us
                << ",\"trigger_done_us\":" << row.trigger_done_us << ",\"queued_packets\":" << row.queued_packets
                << ",\"device_started\":" << (row.triggered ? "true" : "false")
                 << ",\"sequence\":" << row.sequence << ",\"reference_us\":" << row.reference_us
                 << ",\"setpoint_us\":" << (row.setpoint_us ? std::to_string(*row.setpoint_us) : "null");
      auto timing = [this](const char* name, const AudioDevice::Timing& t) {
        playback_ << ",\"" << name << "\":{\"app_us\":" << t.app_us
                  << ",\"position_us\":" << t.position_us << ",\"latency_us\":" << t.latency_us
                  << ",\"reported_latency_us\":" << t.reported_latency_us << ",\"raw_latency_us\":" << t.raw_latency_us
                  << ",\"sink_us\":" << t.sink_us << ",\"transport_us\":" << t.transport_us
                  << ",\"read_index\":" << t.read_index << ",\"write_index\":" << t.write_index
                  << ",\"since_underrun\":" << t.since_underrun
                  << ",\"tlength\":" << t.tlength << ",\"prebuf\":" << t.prebuf << ",\"minreq\":" << t.minreq
                   << ",\"playing\":" << (t.playing ? "true" : "false")
                   << ",\"stream_starvations\":" << t.live_underflows;
         if (t.last_live_underflow)
           playback_ << ",\"underflow_index\":" << t.last_live_underflow->index
                     << ",\"underflow_app_us\":" << t.last_live_underflow->app_us;
         playback_ << "}";
      };
      if (row.before) timing("before", *row.before);
      if (row.after) timing("after", *row.after);
      playback_ << "}\n";
    }
    playback_observations_.clear();
  }
  void Monitor() {
    std::optional<AudioDevice::Route> route;
    {
      std::unique_lock lock(mutex_);
      cv_.wait(lock, [this] { return playback_prepared_ || failed_ || stopping_; });
      if (failed_ || stopping_) return;
      route = playback_route_;
    }
    AudioDevice device;
    if (!route || !device.OpenMonitor(getenv("PULSE_SERVER"), *route)) {
      Fail("sink-input-monitor-open"); return;
    }
    const auto indices = ",\"sink_input\":" + std::to_string(route->sink_input) +
        ",\"sink_index\":" + std::to_string(route->sink) +
        ",\"monitor_source_index\":" + std::to_string(route->monitor_source);
    const auto names = ",\"sink_name\":\"" + route->sink_name + "\",\"monitor_source_name\":\"" + route->monitor_name + "\"";
    const auto identity = indices + names;
    const std::string mode = ",\"mode\":\"sink-input-on-selected-sink\"";
    if (receipt_) receipt_("monitor-route", mode + identity);
    std::ofstream(root_ + "/monitor-route.json") << '{' << mode.substr(1) << identity << "}\n";
    report_("audio-monitor", identity);
    auto emit = [&](const std::string& fields) {
      if (receipt_) receipt_("monitor-sample", fields + indices);
      monitor_ << '{' << fields.substr(1) << identity << "}\n";
    };
    { std::lock_guard lock(mutex_); monitor_prepared_ = true; }
    cv_.notify_all();
    uint64_t position = 0;
    while (!failed_ && !output_lost_) {
      AudioDevice::Capture capture;
      if (!device.Read(now_, &capture)) {
        if (AudioObservation(capture.observation, true)) Fail("monitor-read-or-clock");
        break;
      }
      if (capture.observation.app_us && !AudioObservation(capture.observation, true)) break;
      if (capture.missing_frames) {
        emit(",\"first_sample\":" + std::to_string(position) + ",\"first_app_us\":null,\"timing_valid\":false,\"frames\":0"
            ",\"missing_frames\":" + std::to_string(capture.missing_frames) + ",\"app_us\":" +
            std::to_string(capture.observation.app_us));
        if (!monitor_) { Fail("monitor-evidence-write"); break; }
      }
      if (capture.samples.empty()) {
        if (playback_done_) break;
        std::unique_lock lock(mutex_);
        cv_.wait_for(lock, std::chrono::milliseconds(2));
        continue;
      }
      const auto t = capture.timing.value_or(AudioDevice::Timing{});
      auto measured = [&capture](auto value) { return capture.timing ? std::to_string(value) : "null"; };
      monitor_pcm_.write(reinterpret_cast<const char*>(capture.samples.data()), capture.samples.size() * sizeof(float));
      std::ostringstream fields;
      fields << ",\"first_sample\":" << position << ",\"first_app_us\":" << measured(capture.first_app_us)
          << ",\"timing_valid\":" << (capture.timing ? "true" : "false")
          << ",\"frames\":" << capture.samples.size() / 2 << ",\"app_us\":" << capture.observation.app_us
          << ",\"latency_us\":" << measured(t.reported_latency_us) << ",\"position_us\":" << measured(t.position_us)
          << ",\"raw_latency_us\":" << measured(t.raw_latency_us) << ",\"sink_us\":" << measured(t.sink_us)
          << ",\"source_us\":" << measured(t.source_us) << ",\"transport_us\":" << measured(t.transport_us)
          << ",\"read_index\":" << measured(t.read_index) << ",\"write_index\":" << measured(t.write_index)
          << ",\"playing\":" << (capture.timing ? (t.playing ? "true" : "false") : "null");
      emit(fields.str());
      if (!monitor_pcm_ || !monitor_) { Fail("monitor-evidence-write"); break; }
      position += capture.samples.size() / 2;
    }
  }
  void Render() {
    if (wayland_window_) { RenderWindow(); return; }
    uint64_t tick = 0;
    ReadbackDestinations<2> cpu_destinations;
    std::shared_ptr<const alloy::reference::Picture> front;
    while (!stopping_ && !failed_) {
      {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [this] {
          return stopping_ || failed_ || !display_frames_.empty();
        });
        if (stopping_ || failed_) break;
        SelectLatestAdmission(display_frames_, front);
      }
      if (front) {
        // GPU readback already produced an immutable app-owned BGRA snapshot.
        // Publishing this independently retained Picture is the virtual display
        // commit; copying that entire snapshot again adds no ownership or pixels.
        if (!front->pixels) {
          auto pixels = cpu_destinations.CopyBytes(front->GetByteSize(),
              [&front](void* out, size_t size) { return front->ReadPixels(out, size, 0); });
          if (!pixels) { Fail("display-copy"); break; }
          auto owned = std::make_shared<alloy::reference::Picture>(*front);
          owned->pixels = std::move(pixels); front = std::move(owned);
        }
        const auto at = now_();
        uint64_t latency = 0;
        {
          std::lock_guard lock(mutex_);
          picture_latency_.ObserveAdmission(front->ready_app_us, at);
          latency = picture_latency_.delay_us();
        }
        cv_.notify_all();
        virtual_presentations_.push_back({tick, at, front->GetReferenceTimeUs(), front->ready_app_us,
            latency, front->GetDocumentId(), front->GetGeneration(), Inspect(*front)});
        if (receipt_) receipt_("presented-picture", VirtualPresentationFields(virtual_presentations_.back()));
      }
      ++tick;
    }
  }
  struct VirtualObservation {
    uint64_t tick, app_us, reference_us, ready_us, latency, document, generation;
    PictureCode code;
  };
  static std::string VirtualPresentationFields(const VirtualObservation& row) {
      const auto& code = row.code;
      std::ostringstream fields;
      fields << ",\"tick\":" << row.tick << ",\"app_us\":" << row.app_us
                 << ",\"reference_us\":" << row.reference_us << ",\"ready_app_us\":" << row.ready_us
                 << ",\"picture_latency_us\":" << row.latency << ",\"audio_delay_us\":0"
                 << ",\"document\":" << row.document << ",\"generation\":" << row.generation
                 << ",\"numbered\":" << (code.valid ? "true" : "false") << ",\"number\":" << code.number
                 << ",\"content_hash\":" << code.content_hash << ",\"flash\":" << (code.flash ? "true" : "false")
                 << ",\"response\":" << (code.response ? "true" : "false");
      return fields.str();
  }
  void WriteVirtualPresentations() {
    for (const auto& row : virtual_presentations_)
      presented_ << '{' << VirtualPresentationFields(row).substr(1) << "}\n";
    virtual_presentations_.clear();
  }
  struct NativeObservation { WindowPicture picture; WindowPresentation feedback; uint64_t latency; };
  static std::string NativePresentationFields(const NativeObservation& row, const std::string& fields) {
    const auto& feedback = row.feedback;
    std::ostringstream out;
    out << ",\"tick\":" << feedback.commit << ",\"commit\":" << feedback.commit
        << ",\"app_us\":" << feedback.app_us << ",\"presentation_raw_ns\":" << feedback.raw_ns
        << ",\"refresh_ns\":" << feedback.refresh_ns << ",\"presentation_flags\":" << feedback.flags
        << ",\"mapping_uncertainty_us\":" << feedback.mapping_uncertainty_us
        << ",\"picture_latency_us\":" << row.latency << ",\"audio_delay_us\":0" << fields;
    return out.str();
  }
  void PublishNativePresentations(bool final) {
    // Keep feedback order without waiting for GPU identity readback. After
    // both threads join, only the unresolved tail can remain to be flushed.
    while (native_published_ < native_presentations_.size()) {
      const auto& row = native_presentations_[native_published_];
      const auto identity = row.picture.identity_fields ? row.picture.identity_fields() : std::string{};
      if (row.picture.identity_fields && identity.empty()) {
        if (!final) break;
        Fail("missing-presented-picture-identity");
      }
      if (receipt_) receipt_("presented-picture", NativePresentationFields(row, row.picture.fields + identity));
      ++native_published_;
    }
  }
  void RenderWindow() {
    std::shared_ptr<const alloy::reference::Picture> front;
    std::shared_ptr<const WindowPicture> selected;
    auto select = [this, &front, &selected](uint64_t target_app_us) -> std::shared_ptr<const WindowPicture> {
      auto previous = front;
      const auto selection_started = now_();
      const auto selection = SelectWindowFrame(mutex_, display_frames_, front, target_app_us,
          [this] { return WindowClockSample{offset_, uncertainty_, clock_generation_}; }, now_);
      if (!selection) return nullptr;
      if (previous == front && selected) {
        auto update = std::make_shared<WindowPicture>(*selected);
        // Repainting the current frame does not select a new source. Keep
        // its original selection evidence, but refresh the next frame's wake.
        update->next_due_app_us = selection->next_due_app;
        return update;
      }
      const bool direct_gpu = !front->pixels && front->frame->GetGpuBuffer();
      if (!front->pixels && !direct_gpu) {
        auto pixels = std::make_shared<PixelStorage>(front->GetByteSize());
        if (front->ReadPixels(pixels->data(), pixels->size(), 0) != pixels->size()) {
          Fail("window-picture-copy"); return nullptr;
        }
        auto owned = std::make_shared<alloy::reference::Picture>(*front);
        owned->pixels = std::move(pixels); front = std::move(owned);
      }
      auto picture = std::make_shared<WindowPicture>();
      picture->pixels = front->pixels; picture->width = front->GetWidth(); picture->height = front->GetHeight();
      picture->geometry = front->geometry;
      if (direct_gpu) {
        picture->gpu = NativeGpu(front->frame);
        if (!picture->gpu || (!front->identity && !display_only_)) { Fail("native-gpu-lease"); return nullptr; }
        auto identity = front->identity;
        if (identity) picture->identity_fields = [identity] { return identity->Fields(); };
      }
      picture->stride = front->GetStride(); picture->reference_us = front->GetReferenceTimeUs();
      picture->ready_app_us = front->ready_app_us;
      picture->acquire_ready_app_us = front->acquire_ready_app_us;
      picture->click_marker = front->click_marker;
      picture->document = front->GetDocumentId(); picture->generation = front->GetGeneration();
      picture->selected_app_us = selection_started;
      picture->selected_reference_us = selection->target_reference;
      picture->next_due_app_us = selection->next_due_app;
      picture->clock_generation = selection->clock_generation;
      picture->reference_app_us = selection->reference_app;
      picture->fields = ",\"reference_us\":" + std::to_string(picture->reference_us) +
          ",\"reference_app_us\":" + std::to_string(picture->reference_app_us) +
          ",\"ready_app_us\":" + std::to_string(picture->ready_app_us) +
          ",\"document\":" + std::to_string(front->GetDocumentId()) +
          ",\"generation\":" + std::to_string(front->GetGeneration()) +
          ",\"picture_sequence\":" + std::to_string(front->frame->GetSequence());
      if (!interactive_ && !display_only_ && !direct_gpu) picture->fields += PictureCodeFields(Inspect(*front));
      selected = std::move(picture); return selected;
    };
    uint64_t previous_reference = 0;
    auto presented = [this, &previous_reference](const WindowPicture& picture, const WindowPresentation& feedback) {
      uint64_t latency;
      PresentationTiming timing;
      {
        std::lock_guard lock(mutex_);
        if (picture.reference_us != previous_reference)
          picture_latency_.Observe(picture.reference_us, picture.ready_app_us, feedback.app_us, offset_);
        previous_reference = picture.reference_us;
        latency = picture_latency_.delay_us();
        if (timing_ && feedback.stable && feedback.source_update && feedback.latched_app_us &&
            picture.clock_generation == clock_generation_ && picture.document == timing_document_ &&
            picture.generation == timing_geometry_) {
          auto mapped = [this](uint64_t value) { return PresentationReference(value, offset_, 0); };
          timing = {picture.document, picture.generation, timing_epoch_, picture.reference_us,
              mapped(std::max(picture.ready_app_us, feedback.acquired_app_us)),
              mapped(std::max(picture.selected_app_us, feedback.acquired_app_us)),
              mapped(feedback.submitted_app_us), mapped(feedback.latched_app_us),
              mapped(feedback.app_us), feedback.refresh_ns, 0};
          // Use the selector's actual margin, including output phase variation
          // and both clock mappings, rather than an independent phase offset.
          if (timing.presented >= picture.selected_reference_us)
            timing.uncertainty = timing.presented - picture.selected_reference_us;
          if (static_cast<__int128>(timing.uncertainty) * 1000 >= timing.refresh_ns)
            timing = ClearTiming();
        }
      }
      if (timing_ && timing.document) timing_(timing);
      cv_.notify_all();
      if (interactive_) return;
      auto metadata = picture; metadata.pixels.reset(); metadata.gpu.reset();
      native_presentations_.push_back({std::move(metadata), feedback, latency});
      if (receipt_) PublishNativePresentations(false);
    };
    auto reset = [this] {
      PresentationTiming clear;
      { std::lock_guard lock(mutex_); clear = ClearTiming(); }
      if (timing_ && clear.document) timing_(clear);
    };
    if (!window_.Run(root_, now_, select, presented, report_, [this] { return stopping_ || failed_; },
                     reset, interactive_, resize_))
      Fail("native-wayland-presentation");
  }
  void RecordAudio() {
    std::vector<float> zeros(960, 0);
    for (;;) {
      CefRefPtr<AlloyGuestAudioPacket> packet;
      uint64_t origin;
      {
        std::unique_lock lock(queue_locks_.RecorderAudioMutex());
        record_audio_cv_.wait(lock, [this] { return stopping_ || failed_ || !record_audio_.empty(); });
        if (record_audio_.empty()) { if (stopping_ || failed_) break; else continue; }
        packet = record_audio_.front(); record_audio_.pop_front();
        origin = audio_base_;
      }
      // Use every packet's absolute session reference, not a second timeline
      // reconstructed from the first timestamp and a source sample counter.
      const uint64_t target = RecordingTarget(packet->GetReferenceTimeUs(), origin, 48000, audio_samples_);
      if (target < audio_samples_) { Fail("recorder-overlapping-audio-reference"); break; }
      if (target > audio_samples_) {
        timestamp_gap_frames_ += target - audio_samples_;
        report_("recorder-timestamp-gap", ",\"frames\":" + std::to_string(target - audio_samples_));
      }
      while (audio_samples_ < target) {
        auto frames = std::min<uint64_t>(480, target - audio_samples_);
        audio_.write(reinterpret_cast<const char*>(zeros.data()), frames * 8);
        audio_samples_ += frames;
      }
      auto samples = Interleaved(packet);
      if (samples.empty()) { Fail("recorder-audio-copy"); break; }
      audio_.write(reinterpret_cast<const char*>(samples.data()), packet->GetFrames() * 8);
      audio_samples_ += packet->GetFrames();
      source_audio_frames_ += packet->GetFrames();
      if (!audio_) { Fail("recorder-audio-write"); break; }
      cv_.notify_all();
    }
    audio_done_ = true; cv_.notify_all();
  }
  void InspectReadbacks() {
    for (;;) {
      ReadbackJob job;
      {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [this] { return stopping_ || failed_ || !readback_frames_.empty(); });
        if (failed_ || (readback_frames_.empty() && stopping_)) break;
        job = std::move(readback_frames_.front()); readback_frames_.pop_front();
      }
      auto snapshot = std::make_shared<alloy::reference::Picture>(*job.picture);
      snapshot->pixels = snapshot->gpu_reader->Read(snapshot->frame);
      job.picture->click_marker->store(snapshot->pixels ? ClickMarker(*snapshot) : 1);
      window_.Wake();
    }
  }

  void SubmitReadbacks() {
    for (;;) {
      ReadbackJob job;
      size_t slot;
      {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [this] {
          return failed_ || (stopping_ && readback_frames_.empty()) ||
              (!readback_frames_.empty() && readback_slots_.CanReserve());
        });
        if (failed_ || (stopping_ && readback_frames_.empty())) break;
        slot = *readback_slots_.Reserve();
        job = std::move(readback_frames_.front()); readback_frames_.pop_front();
      }
      auto pending = job.picture->gpu_reader->Submit(job.picture->frame, slot);
      const bool submitted = bool(pending);
      {
        std::lock_guard lock(mutex_);
        if (submitted)
          readback_peak_in_flight_ = std::max(readback_peak_in_flight_, readback_slots_.InFlight());
        submitted_readbacks_.push_back({std::move(job), std::move(pending)});
      }
      cv_.notify_all();
      // Let the completion lane report the error in ingress order.
      if (!submitted) break;
    }
    { std::lock_guard lock(mutex_); readback_submit_done_ = true; }
    cv_.notify_all();
  }

  void CompleteReadbacks() {
    for (;;) {
      SubmittedReadback submitted;
      {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [this] { return failed_ || readback_submit_done_ || !submitted_readbacks_.empty(); });
        if (failed_ || submitted_readbacks_.empty()) break;
        submitted = std::move(submitted_readbacks_.front()); submitted_readbacks_.pop_front();
      }
      auto& job = submitted.job;
      auto snapshot = std::make_shared<alloy::reference::Picture>(*job.picture);
      if (submitted.pending) {
        auto completed = submitted.pending->Complete();
        snapshot->pixels = std::move(completed.pixels);
        snapshot->readback_timing = completed.timing;
      }
      snapshot->readback_ready_app_us = now_();
      if (!snapshot->pixels) {
        Fail(job.recorder_slot ? "recorder-gpu-readback" : "identity-gpu-readback");
        break;
      }
      submitted.pending.reset();
      {
        // CPU END completed. Let GPU submit reuse the slot while this lane
        // publishes identity; neither action releases a recorder credit.
        std::lock_guard lock(mutex_);
        readback_slots_.ReleaseOldest();
      }
      cv_.notify_all();
      if (snapshot->on_readback) snapshot->on_readback(*snapshot);
      // Encoder backlog retains only CPU bytes/metadata, not engine GPU slots.
      snapshot->ReleaseFrameAfterReadback();
      job.picture.reset();
      {
        std::lock_guard lock(mutex_);
        picture_admission_.ReadbackFinished();
        if (job.recorder_slot) record_frames_.Complete(job.recorder_slot, std::move(snapshot));
      }
      cv_.notify_all();
    }
    { std::lock_guard lock(mutex_); readback_done_ = true; }
    cv_.notify_all();
  }

  static void WriteReadbackTiming(std::ostream& out, const std::optional<ReadbackTiming>& timing) {
    if (!timing) return;
    out << ",\"readback\":{\"staging\":\"" << (timing->cached_xe ? "xe-wb" : "gbm-linear")
        << "\",\"staging_recreated\":" << (timing->staging_recreated ? "true" : "false")
        << ",\"destination_reprovisioned\":" << (timing->destination_reprovisioned ? "true" : "false")
        << ",\"setup_us\":" << timing->setup_us << ",\"staging_setup_us\":" << timing->staging_setup_us
        << ",\"acquire_us\":" << timing->acquire_us
        << ",\"blit_us\":" << timing->blit_us << ",\"register_us\":" << timing->register_us
        << ",\"release_wait_us\":" << timing->release_wait_us << ",\"begin_cpu_us\":" << timing->begin_cpu_us
        << ",\"destination_setup_us\":" << timing->destination_setup_us
        << ",\"destination_us\":" << timing->destination_us << ",\"copy_us\":" << timing->copy_us
        << ",\"end_cpu_us\":" << timing->end_cpu_us
        << ",\"total_us\":" << timing->total_us << '}';
  }
  void RecordVideo() {
    std::shared_ptr<const alloy::reference::Picture> current;
    std::vector<uint8_t> packed;
    PictureAdmissionTimeline timeline;
    for (;;) {
      uint64_t wanted = 0;
      {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [this] { return failed_ || record_frames_.HasReadyPicture() || (stopping_ && readback_done_); });
        if (failed_) break;
        if (!record_frames_.HasReadyPicture()) break;
        current = record_frames_.TakeReadyPicture();
        picture_admission_.RecorderDequeued();
        wanted = current->GetReferenceTimeUs();
      }
      uint64_t pts = 0;
      if (!timeline.Accept(*current, &pts)) { Fail("recorder-nonmonotonic-picture-admission"); break; }
      video_base_ = timeline.origin_us();
      const size_t stride = current->GetStride();
      const auto size = NativeRecordingSize(current->GetWidth(), current->GetHeight(), stride);
      if (!size) { Fail("recorder-video-geometry"); break; }
      const auto encoded_pixels = PackPicture(*current, *size, packed);
      if (encoded_pixels.empty()) { Fail("recorder-video-copy"); break; }
      const auto code = Inspect(*current);
      if (video_geometry_.NeedsSegment(*size) && !StartVideoSegment(*size, pts)) {
        Fail("encoder-start"); break;
      }
      auto delay = recorder_delay_.load();
      if (delay) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
      const auto prefix = video_pipe::PicturePrefix(video_geometry_.SegmentPts(pts), encoded_pixels.size());
      if (!Write(video_pipe_, prefix.data(), prefix.size()) ||
          !Write(video_pipe_, encoded_pixels.data(), encoded_pixels.size())) { Fail("encoder-pipe"); break; }
      std::ostringstream fields;
      fields << ",\"index\":" << video_frames_ << ",\"target_ref_us\":" << wanted
                  << ",\"reference_us\":" << current->GetReferenceTimeUs()
                  << ",\"ready_app_us\":" << current->ready_app_us
                  << ",\"readback_ready_app_us\":" << current->readback_ready_app_us
                 << ",\"pts_us\":" << pts
                << ",\"generation\":" << current->GetGeneration()
                << ",\"width\":" << size->width << ",\"height\":" << size->height
                << ",\"numbered\":" << (code.valid ? "true" : "false") << ",\"number\":" << code.number
                << ",\"content_hash\":" << code.content_hash
                << ",\"flash\":" << (code.flash ? "true" : "false");
      const auto row = fields.str();
      if (receipt_) receipt_("recorded-picture", row);
      recorded_ << '{' << row.substr(1);
      WriteReadbackTiming(recorded_, current->readback_timing);
      recorded_ << "}\n";
      ++video_frames_;
    }
  }

  static std::span<const uint8_t> PackPicture(const alloy::reference::Picture& picture,
                                             RecordingSize size, std::vector<uint8_t>& packed) {
    if (picture.pixels) {
      if (picture.pixels->size() != size.Bytes()) return {};
      return {picture.pixels->data(), picture.pixels->size()};
    }
    packed.resize(size.Bytes());
    if (picture.GetStride() == size.RowBytes()) {
      if (picture.ReadPixels(packed.data(), packed.size(), 0) != packed.size()) return {};
    } else {
      for (int y = 0; y < size.height; ++y) {
        if (picture.ReadPixels(packed.data() + y * size.RowBytes(), size.RowBytes(),
                              y * picture.GetStride()) != size.RowBytes()) return {};
      }
    }
    return packed;
  }

  void CloseVideoPipe() {
    if (video_pipe_ >= 0) { close(video_pipe_); video_pipe_ = -1; }
  }

  bool StartVideoSegment(RecordingSize size, uint64_t pts_us) {
    CloseVideoPipe();
    // Let the previous encoder drain while the new one starts. Bound the
    // number of live children on rapid successive changes; only this worker
    // can wait, never playback or SDK dispatch.
    if (encoders_.size() == 2) {
      const bool ok = Wait(encoders_.front());
      encoders_.pop_front();
      if (!ok) return false;
    }
    int pipe[2];
    if (pipe2(pipe, O_CLOEXEC)) return false;
    const auto suffix = std::to_string(video_segments_.size());
    const auto file = "video-part-" + suffix + ".mkv";
    const auto log = video_segments_.empty() ? "encoder.log" : "encoder-" + suffix + ".log";
    const auto encoder = Spawn({"ffmpeg", "-hide_banner", "-nostdin", "-n", "-copyts", "-f", "matroska", "-i", "pipe:0",
        "-an", "-c:v", "libx264rgb", "-preset", "ultrafast", "-crf", "0", "-pix_fmt", "bgr0",
        "-x264-params", "repeat-headers=1", "-fps_mode", "passthrough", "-enc_time_base", "1:1000000",
        "-g", "60", "-threads", "8", root_ + "/" + file}, pipe[0], root_ + "/" + log);
    close(pipe[0]); video_pipe_ = pipe[1];
    if (encoder < 0) { CloseVideoPipe(); return false; }
    encoders_.push_back(encoder);
    video_geometry_.BeginSegment(size, pts_us);
    video_segments_.push_back({file, video_geometry_.base_us()});
    const auto header = video_pipe::Header(size.width, size.height);
    return Write(video_pipe_, header.data(), header.size());
  }

  bool FinishVideoEncoding() {
    CloseVideoPipe();
    bool ok = !video_segments_.empty();
    for (const auto encoder : encoders_) if (!Wait(encoder)) ok = false;
    encoders_.clear();
    if (!ok || failed_) return false;
    if (video_segments_.size() == 1)
      return rename((root_ + "/" + video_segments_[0].file).c_str(), (root_ + "/video.mkv").c_str()) == 0;
    const std::string path = root_ + "/video-parts.ffconcat";
    std::ofstream list(path);
    list << "ffconcat version 1.0\n";
    for (size_t i = 0; i < video_segments_.size(); ++i) {
      const auto& part = video_segments_[i];
      list << "file " << part.file << "\ninpoint 0\n";
      if (i + 1 < video_segments_.size())
        list << "duration " << video_segments_[i + 1].base_us - part.base_us << "us\n";
    }
    list.close();
    if (!list) return false;
    const bool joined = Wait(Spawn({"ffmpeg", "-hide_banner", "-nostdin", "-n", "-copyts",
        "-f", "concat", "-safe", "1", "-i", path, "-c:v", "copy", root_ + "/video.mkv"},
        -1, root_ + "/video-concat.log"));
    if (joined) for (const auto& part : video_segments_) unlink((root_ + "/" + part.file).c_str());
    return joined;
  }
  std::atomic<bool> started_{false};
  std::atomic<bool> stopping_{false}, failed_{false}, playback_done_{false}, audio_done_{false};
  std::atomic<bool> output_lost_{false};
  std::atomic<unsigned> recorder_delay_{0};
  std::atomic<uint64_t> display_retired_pictures_{0};
  PlayerQueueLocks queue_locks_;
  std::mutex& mutex_ = queue_locks_.StateMutex();
  std::condition_variable cv_;
  std::condition_variable playback_cv_, record_audio_cv_;
  std::string root_;
  std::function<uint64_t()> now_;
  Report report_, receipt_;
  Timing timing_;
  std::shared_ptr<InteractiveWindow> interactive_;
  bool display_only_ = false;
  WaylandWindow::Resize resize_;
  uint64_t timing_epoch_ = 1, timing_document_ = 0, timing_geometry_ = 0, clock_generation_ = 0;
  int video_pipe_ = -1;
  std::deque<pid_t> encoders_;
  RecordingGeometry video_geometry_;
  struct VideoSegment { std::string file; uint64_t base_us; };
  std::vector<VideoSegment> video_segments_;
  bool clock_ready_ = false, source_stopped_ = false;
  std::optional<int64_t> playback_offset_;
  uint64_t source_state_epoch_ = 0;
  bool playback_prepared_ = false, monitor_prepared_ = false;
  unsigned live_intake_stall_ = 0;
  // Both calling threads finish before the playback stream is destroyed.
  AudioDevice output_;
  std::optional<AudioDevice::Route> playback_route_;
  bool wayland_window_ = false;
  WaylandWindow window_;
  std::vector<NativeObservation> native_presentations_;
  size_t native_published_ = 0;
  std::deque<VirtualObservation> virtual_presentations_;
  struct PlaybackObservation {
    uint64_t app_us, source_end_us, device_latency_us, arrival_us, dequeued_us;
    uint64_t wait_started_us, before_observe_done_us, write_started_us, write_done_us;
    uint64_t after_observe_started_us, after_observe_done_us, trigger_started_us, trigger_done_us;
    size_t queued_packets;
    bool silence, triggered;
    uint64_t sequence, reference_us;
    std::optional<AudioDevice::Timing> before;
    std::optional<AudioDevice::Timing> after;
    std::optional<double> setpoint_us;
  };
  std::deque<PlaybackObservation> playback_observations_;
  struct LiveAudioShed {
    std::optional<LiveAudioUnderflow::Event> underflow;
    uint64_t app_us, generation;
    size_t requested, frames, before, after;
    uint64_t start, end, retained, submitted, total;
    double setpoint_before, setpoint_after, projected_before, projected_after, sink_frames, ratio;
  };
  std::deque<LiveAudioShed> live_audio_sheds_;
  uint64_t playback_live_shed_frames_ = 0;
  std::deque<AudioDevice::Observation> playback_clock_, monitor_clock_;
  AudioDevice::Observation last_playback_clock_, last_monitor_clock_;
  int64_t offset_ = 0;
  uint64_t uncertainty_ = 0, audio_base_ = 0, audio_admission_base_ = 0, video_base_ = 0;
   PictureLatency picture_latency_;
  uint64_t audio_samples_ = 0, video_frames_ = 0, video_gaps_ = 0, audio_gaps_ = 0;
    uint64_t source_audio_frames_ = 0, timestamp_gap_frames_ = 0, playback_source_audio_frames_ = 0;
  uint64_t playback_device_starts_ = 0, playback_stream_starvations_ = 0;
  std::deque<std::shared_ptr<const alloy::reference::Picture>> display_frames_;
  RecorderPictureQueue<alloy::reference::Picture> record_frames_;
  struct ReadbackJob {
    std::shared_ptr<const alloy::reference::Picture> picture;
    RecorderPictureQueue<alloy::reference::Picture>::Slot recorder_slot;
  };
  std::deque<ReadbackJob> readback_frames_;
  struct SubmittedReadback {
    ReadbackJob job;
    std::shared_ptr<GpuReader::PendingReadback> pending;
  };
  std::deque<SubmittedReadback> submitted_readbacks_;
  ReadbackSlots readback_slots_;
  size_t readback_peak_in_flight_ = 0;
  PictureAdmission picture_admission_;
  bool readback_submit_done_ = false, readback_done_ = false;
  struct PlayPacket { CefRefPtr<AlloyGuestAudioPacket> packet; uint64_t arrival_us; };
  std::deque<PlayPacket> play_audio_;
  std::deque<CefRefPtr<AlloyGuestAudioPacket>> record_audio_;
  std::ofstream presented_, recorded_, playback_, monitor_, monitor_pcm_, audio_;
  std::thread playback_thread_, monitor_thread_, audio_thread_, renderer_thread_;
  std::thread readback_submit_thread_, readback_thread_, recorder_thread_;
};
Player::Player() : failed_gpu_(std::make_unique<WindowGpuRetirements>()) {}
Player::~Player() = default;
bool Player::Start(std::string root, std::function<uint64_t()> clock, Report report,
                   bool wayland_window, Timing timing, std::shared_ptr<InteractiveWindow> interactive,
                   WaylandWindow::Resize resize, bool display_only, Report receipt) {
  if (GetState()) return false;
  auto state = std::make_shared<State>(failed_gpu_.get());
  if (!state->Start(std::move(root), std::move(clock), std::move(report), wayland_window,
                    std::move(timing), std::move(interactive), std::move(resize), display_only, std::move(receipt))) return false;
  {
    std::lock_guard lock(state_mutex_);
    // Samples can precede Start or arrive while native device setup blocks.
    // Apply the latest one and publish the consumer under the same owner lock,
    // so there is no lost-sample gap between preparation and publication.
    if (clock_.generation) state->Clock(clock_.offset, clock_.uncertainty, clock_.generation);
    state_ = std::move(state);
  }
  return true;
}
std::shared_ptr<Player::State> Player::GetState() { std::lock_guard lock(state_mutex_); return state_; }
void Player::Picture(const alloy::reference::Picture& picture) { if (auto state = GetState()) state->Picture(picture); }
void Player::Audio(CefRefPtr<AlloyGuestAudioPacket> packet) { if (auto state = GetState()) state->Audio(packet); }
void Player::Clock(int64_t offset, uint64_t uncertainty, uint64_t generation) {
  if (!generation) return;
  std::lock_guard lock(state_mutex_);
  clock_ = {offset, uncertainty, generation};
  if (state_) state_->Clock(offset, uncertainty, generation);
}
void Player::SourceState(const std::string& value) { if (auto state = GetState()) state->SourceState(value); }
void Player::RecorderDelay(unsigned value) { if (auto state = GetState()) state->RecorderDelay(value); }
bool Player::StallLiveIntakeForTest(unsigned value) {
  auto state = GetState();
  return state && state->StallLiveIntakeForTest(value);
}
bool Player::Finish() { auto state = GetState(); return state && state->Finish(); }
void Player::OnSessionClosed() { failed_gpu_->OnSessionClosed(); }
}  // namespace alloy::reference
