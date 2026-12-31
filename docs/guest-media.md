<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Experimental guest GPU leases, PCM and source time

`view->GetMedia()` attaches through the existing guest session's ordered
extension dispatch and inherited resource lane. It is not another session,
transport or request-context owner. The `media` feature currently means PCM
and source timing. GPU pictures use M3's same stream/resource/release route,
not another media session. Fake-backend CPU tests do not establish hardware
performance or normal-video 1080p60 performance.

## Optional Linux GPU pictures

An app can request GPU pictures with an explicit Linux DRM render node.
Headless Ozone uses GBM to allocate DMA-BUFs on that node and uses surfaceless
EGL to render and import them. `OnPrepared` reports `IsAvailable("gpu_pictures")`
only after a private accelerated frame has been copied and fenced. If the
node, allocator, or capture is unavailable, the report says why and the app
can accept shared-memory CPU pictures under the same protection, or decline.
The legacy `gpu_display` parameter is ignored and can be empty. Only an app
presenter can connect to Wayland; the guest receives no desktop display service.

Without an admitted render node and allocator at startup, the guest selects the
software display compositor and still uses timestamped frame-sink capture.
The Linux limits report records `startup_compositor` (`software` or `gpu`)
separately from live picture availability. `OnPrepared` and its
`IsAvailable("gpu_pictures")` remain startup snapshots. Recovery changes
capture preference, not the startup compositor selection or device grant.

Call the same stream Start/Configure methods with app-selected slot/byte credits.
In a GPU-enabled session, each view may switch between GPU and CPU pictures at
any frame, in either direction. Apps must accept both and use `GetGpuBuffer()`
on each frame to choose how to read it. A null result identifies a CPU picture.
There is no new callback or renegotiation to acknowledge.
For a GPU frame, `GetGpuBuffer()` returns a separately retainable counted
`AlloyGpuBuffer` lease (declared in `include/alloy/alloy_gpu.h` and shared with
[regular-view GPU frames](regular-gpu-frames.md)).
GetStride is zero and ReadPixels returns zero: no hidden CPU readback. The GPU
lease exposes its render-node device identity, DRM ARGB8888/sRGB/premultiplied
format, modifier, and all plane strides/offsets. CopyPlaneHandle and
CopyAcquireFence return new app-owned CLOEXEC descriptors, or -1. Import/wait
the acquire sync_file before reading. Descriptor numbers are not wire identity.

CEF planes are borrowed only during OnAcceleratedPaint. The native EGL/GBM
adapter copies the full visible image into different transport-owned storage
and completes every source read before returning, including on error exits.
It preserves/restores native EGL state and uses explicit system EGL entry
points rather than Chromium's ANGLE symbols. Original source/reference time,
document, geometry generation, surface, attempted sequence and gaps accompany
the ordinary M3 control announcement and SCM_RIGHTS resource packet.

Presentation and recording retain frame or GPU-buffer references independently.
Each asynchronous GPU consumer calls AddReleaseFence with its sync_file before
dropping its reference. The input FD is duplicated, not stolen. The last counted
reference retires storage only after every consumer fence has ended, by
completing or by failing, using one stream-owned asynchronous retirement
worker. Native paint/UI/audio callbacks never wait for a consumer. Failed
fences do not authorize producer slot reuse.
Retained descriptors remain valid after navigation, resize, GPU generation loss
and session close. If no fence is registered, dropping the last reference means
the app has already completed all GPU use.

Capacity includes retained old generations. GPU credits conservatively charge
each plane's complete FD extent, even if planes share backing. A full pool or
resource lane drops a new picture and advances explicit loss/sequence counters;
it never overwrites a lease, spills to disk or waits on an app. GPU recovery
uses shared-memory readback during an outage and retries after Chromium's
replacement GPU service is ready, with extra backoff for allocation/copy
failures. If repeated failures reach Chromium's crash limit, the guest stays
on CPU pictures for the rest of the session. A fresh copier and capture
generation do not change old leases' tokens or credits.

CPU-only tests cover layout/extent validation, fake callback-to-owned copies,
exhaustion, original-owner/token release, generation retirement, independently
retained public frame/buffer references and delayed/multiple/failed fence
retirement. Ordinary files/eventfds are rejected at real dma-buf/sync_file
ingress. Fake storage and fence probes do not prove native driver behavior.

## App-only sound

The guest Linux audio-manager factory selects its virtual timer-backed output
before native backend initialization or enumeration. It never creates a
Pulse, ALSA or CRAS manager. Only the app has a playback destination. This
remains true before capture starts, if capture errors, after it stops and
during teardown. CEF's tab-loopback mute is not the speaker boundary.

Call `GetMedia()->Start(handler, rate, channel_layout, frames_per_packet,
packet_slots, byte_budget)` when somebody listens. Chromium validates the requested format.
The callback `OnStreamState("configured", ...)` confirms admission; a true
return from Start only confirms queueing. Attaching to an already audible
page starts capture using that actual native source. Navigation stops the old
capture before replacement admission rather than relabelling its queued PCM.
Missing/error states never enable native playback or disk spill.

The audio callback copies planar float32 samples into preallocated sealed memfd
slots before returning to CEF. No consumer callback runs there, and a held slot
is never overwritten. The app retains separate counted packet references for
playback and recording; the last release returns only that original owner/token.
The slots and byte budget include retained old-source leases. Exhaustion drops
new packets, advances sample positions and reports gaps. Native glitch duration
and source epochs are preserved. Old packet samples remain readable after close.
Memfds and app memory may swap; this is not a physical no-disk guarantee.

### Stop and start again

Call `Stop()` when the last listener has left. The guest then ends its native capture,
and the page's sound costs what it did before anybody listened. The page notices nothing.

| # | Promise |
|---:|---|
| 1 | No packet follows. Called from another thread, `Stop()` does not wait for an `OnAudioPacket` that is already under way, so that one may still come |
| 2 | `OnStreamState("stopped", ...)` follows when the native capture has ended, unless a new `Start` came first. No packet of that capture comes after it |
| 3 | `Start` works again as often as wanted, also while the page plays, and with another format |
| 4 | Packets of the new capture have later times on the same session clock, a higher generation, and sequence and loss counts that go on |
| 5 | Packets that the app still holds stay readable. They keep their memory in the guest until released, and do not count for the slots of the new capture |
| 6 | `Stop()` belongs to this view's capture only. Calls, their microphone and other views go on |
| 7 | `Stop()` returns false, and does nothing, before a `Start`, a second time, and after the view closed |
| 8 | After `OnUnavailable`, call `Stop()` before the next `Start` |

## One reference clock

Input dispatch, extension receipts, frame references and PCM share one immutable
session TimeTicks origin. Frames keep callback capture time separately from
Chromium's original frame reference and capture-relative source timestamp.
`HasReferenceTime()` distinguishes a missing reference; arrival time is never
silently substituted. Guest software composition uses timestamped frame-sink
capture too, not the direct software Draw IPC that lacks a source reference.

PCM's `GetReferenceTimeUs()` describes the first sample on the session clock.
`GetSourceTimeUs()` preserves Chromium audio TimeTicks in microseconds, not the
legacy CEF callback's truncated milliseconds or its misleading epoch wording.
Source generations reset sample positions after navigation/restart/discontinuity;
the session clock itself does not reset or move backwards.

`SynchronizeClock()` exchanges four timestamps and reports
`guest_us = app_us + offset_us`, an uncertainty bound and mapping generation.
The tightest compatible sample is retained. Incompatible intervals start a new
mapping epoch. Generation zero explicitly retires a failed/cancelled exchange;
final OnClosed retires remaining exchanges. It needs a handler but no sound capture:
`Attach(handler)` gives one without a capture, and exchanges go on after `Stop()`. Use `GetAppTimeUs()` for app input
capture in the same domain. The app schedules video against its playback
device's presentation clock, with its own buffering/resampling and loss choices.

## Reference consumers and acceptance

`alloy_guest_media_consumer` is a test app, not part of the guest library. Its
virtual display presents the newest admitted picture in its own framebuffer.
Its playback and monitor require an explicit Pulse server. By default they use
the private `alloy_app` sink and its monitor, never the default desktop. The
user-run hardware acceptance driver reads the current default sink and requires
a real `alsa_output.*` hardware sink with an ALSA card association, rejecting
null, virtual and network outputs. It explicitly selects that sink with
`PULSE_SINK`; playback and a direct monitor of only that playback sink-input
then share that hardware destination. The monitor is bound before connection
and verifies that its source monitors the actual playback sink. Other programs'
audio cannot enter this observation. Closing other audio players is useful
advice to reduce desktop load, not a test prerequisite.
This does not change the server's default device,
volume, profile or routing for other applications. `hardware.json` records its
name, card, active profile, sample specification and reported latency.
Recording uses independent references/queues, an app-owned FFmpeg encoder,
audio file and final muxer. The lossless RGB encoder keeps every picture at
native dimensions, including odd widths and heights. A geometry change starts
a new video segment; its millisecond-aligned base preserves each picture's
app-admission PTS when FFmpeg joins the segments without re-encoding.
The file counts whole milliseconds: a picture gets the nearest one, and one
that would share it with the picture before gets the next. `recorded.jsonl`
keeps the exact microseconds.
The recorded audio is source PCM, not the playback sink monitor. Only the live
audio observation uses that monitor. Final muxing stream-copies both encoded
video and float PCM with their app-admission offsets; it never re-encodes PCM
through a filter path that can reset the first audio timestamp to zero.
`monitor-route.json` identifies the playback sink-input, sink and monitor source.
Every `monitor.jsonl` PCM chunk records Pulse's sound-card-domain stream time,
signed reported latency, sink/source/transport latency and read/write indices.
Signed latency is retained even when samples have not yet played. Its app-clock
mapping subtracts that signed latency and the chunk duration after consumption;
it is not a producer timer or a new virtual sink. Hardware results summarize
the route and reported latency ranges and retain the raw timing evidence.
The reference app selects eight queued video and 32 queued audio recorder
credits, below its negotiated 16 picture/64 PCM slots. Recorder overload is
reported and does not synchronously stall presentation or guest callbacks.

The opt-in hardware bundle diagnostic `./run-guest-test --desktop-impact 60`
compares three 60-second phases on the user's native Wayland output: a tiny
frame-callback-driven SHM probe alone, the normal Alloy fixture and sound
without recording, and the full load including recording. The no-recording
phase does not open recorder files, queue recorder work, or read back pictures
for frame identities. Each phase preserves `probe.jsonl` with raw commit and
`wp_presentation` receipts; `summary.json` gives sequence gaps/minute and
commit-to-present percentiles. Sequence gaps require VSYNC and hardware
completion on the same output/clock. Nested compositor feedback can provide
timestamps but not real KMS sequence counts. This does not change the normal
acceptance gates or measure input-to-photon latency.

The bundle runner supports `--short-only` for a 60-second smoke without
launching sustained acceptance; its summary explicitly records that full
acceptance was not run. The default command still runs both stages.

The user-run acceptance bundle selects `--wayland-window`. This app-only native
consumer opens an ordinary xdg_toplevel in the user's existing Wayland session;
it starts no compositor and changes no desktop or audio settings. The original
WAYLAND_DISPLAY and XDG_RUNTIME_DIR remain connection inputs, while writable
HOME/config/cache/data/state and TMPDIR are bundle-local. Missing session prints
`Run this from your niri desktop session.` The explicit GPU source display
socket for this route is the same existing session socket, not a newly created
private display. The guest still uses its existing sanitized launch boundary.

Native GPU ingress admits the public dma-buf lease without waiting for CPU
readback. The presenter waits the original acquire fence, imports the advertised
format/modifier through linux-dmabuf and uses viewporter for normal-window
geometry. Each imported buffer owns an independent lease. On wl_buffer.release,
kernel-exported sync_files covering every plane's consumers are registered as
release fences before that lease retires. Failure is explicit, not a CPU
fallback. CPU pictures use released app-owned wl_shm buffers instead. Neither
path changes source/recording geometry or transport/audio buffer requests.
Frame callbacks pace repaints; source references determine
which pictures are eligible for the next actual scanout opportunity, with no
added picture holdback. A ready source picture can update a released surface buffer even while the single requested
repaint callback is pending. It does not allocate additional buffers on that path.
A distinct source-latch callback owns each new source update until the compositor
has sampled it; another source cannot overwrite that unlatched picture. Repaint
cadence still uses one separate callback. Source changes therefore do not wait behind an
obsolete repaint selected before copying/scaling. Picture arrival and clock
updates wake the native consumer through its own eventfd; the earliest queued
source deadline bounds its wait. Repaints damage/commit existing surface content
without attaching or re-scaling another buffer. On fixed-refresh VSYNC output,
actual feedback phase, output sequence and refresh period identify the next
opportunity; observed phase variation and clock-mapping uncertainty reduce the
selection horizon. Already-ready pictures for that opportunity may be submitted
before their reference. Unknown or variable cadence retains due-only selection.
Actual feedback before a picture's app-mapped reference is an explicit failure,
not a clamped or excluded observation. The latest picture is
repainted even without a new source picture so source inactivity cannot conceal
callback suppression. Independent recorder readback and encoding workers share
the unchanged eight queued recorder credits plus the active encoder. Readback
uses two reusable staging slots and copies packed BGRA into a bounded CPU
destination pool allocated when the readback geometry changes. Each destination
stays immutable until the last recorder or snapshot reader releases it. Copy
and buffer setup are timed separately in `recorded.jsonl`. Readback publishes
decoded identity, then releases its engine frame; encoder backlog holds only
CPU bytes and metadata. Final presentation rows resolve that identity after
recorder drain, retaining the actual feedback timestamp. When
all readback slots are occupied, the recorder logs a gap and identifies the
affected presentation as missing identity, without stalling native presentation.
Recorder gaps still fail normal recording acceptance.

wp_presentation feedback owns a unique surface-commit ID and immutable picture
identity. Only actual presented feedback supplies native presented.jsonl times;
commits, discards, pending feedback, callbacks and output modes are separately
recorded in display.jsonl. Raw clock timestamps, refresh periods, sequence and
flags are retained. CLOCK_MONOTONIC and CLOCK_MONOTONIC_RAW are explicitly
bracket-mapped to the app clock at feedback receipt; receipt time is never used
as presentation time. The selected output comes from sync_output, not monitor
enumeration order. hardware.json includes per-stage refresh/feedback summaries
and paths to the full raw evidence.

Admission timestamps are shared by the independent display/recording references.
Recorded picture rows retain readiness even for unsubmitted pictures; display
rows retain selection time/reference and post-copy submission time. Together
these distinguish late availability from app sampling and compositor loss.

Callbacks or presentation feedback stopping for more than 250 ms, or callbacks
sustained below 75% of synchronized output refresh over at least two seconds,
make their affected intervals INVALID. Ordinary missed vblanks stay valid and
are measured, including short-gap callback estimates and actual presentation
sequence gaps in `visibility.missed_frames`. An isolated discarded picture under healthy cadence remains
a measured missing presentation, not an excuse to invalidate a frame-rate
failure. Every invalid interval is retained. Live A/V, drift, presentation rate
and input grade only observations wholly within valid intervals; they resume
after feedback returns. Missing observations and intervals crossing a hidden
episode are never replaced or cross-matched to a later input probe. Independent
delivery, recording and source-PCM checks include the entire recording, even
while the screen is hidden. Recorder/I/O/protocol faults remain failures.
No early source-reference presentation is excluded. These protocol
signals cannot prove absence of partial occlusion: the user must keep the whole
window visible and uncovered. Synthetic cloud output proves this consumer and
classification logic only, never real-display or protected GPU acceptance.
During collection the runner prints `Window hidden: keep it visible` when
callbacks or presentation feedback stop for a quarter-second, without waiting
for them to resume, or on sustained throttling. Acceptance gates are unchanged.
The guest, native audio and recorder do not stop for this condition. The full
invocation collects 30 minutes of valid presentation time, with the existing
warmup/close observation headroom, up to a hard 60-minute wall collection cap
across the invocation. Valid minutes are printed every minute. At the cap it
reports `insufficient valid coverage`, valid minutes and the invalid intervals;
it never claims full acceptance from a shorter valid sample. Normal duration,
including finalization/analysis, is about 35-40 minutes when the screen stays on.
Normal recording finalization and existing cleanup/Ctrl-C handling follow
collection; the cap never authorizes force-killing a draining recording.
The source fixture lasts 3620 seconds with monotone unique IDs, not a loop that
resets IDs or timestamps. See `tools/guest_test_support/media/ark-instructions.md`.
Expected fixture HTTP connection resets and broken pipes are silent; other
request errors go to the stage's `fixture-errors.log`, not the terminal.

The hardware bundle gates live A/V at 40 ms maximum absolute offset and
20 ms absolute drift, comparing actual compositor presentation with actual
audio playback. It saves the file's offset and drift as `recorded_av` in
`result.json` for diagnosis only: the file timestamps reflect when media
reaches the app, not when it reaches the screen and speakers. The recording's
own checks still gate acceptance, including picture count and order, PCM frame
counts, recorder gaps, encoding and muxing, preserved picture PTS, and full-run
duration.

With `--gpu-adapter <render-node>`, the test app
imports the public dma-buf lease through system EGL/GBM, checks the adapter,
waits its acquire sync_file, blits at native size into a reusable app-owned
linear DMA-BUF and registers a real release sync_file. On supported Xe nodes
the staging buffers use CPU-cached system memory with 64-byte-aligned rows;
other nodes use ordinary linear GBM buffers. Two recorder slots let the next
blit run while the FIFO completion worker waits for the earlier fence and
copies its mapped rows within a DMA-BUF CPU read access interval. This needs
no GPU-wide finish. Recorder rows include staging kind and per-stage timing.
The immutable BGRA bytes are shared by the virtual
display and encoder, which keep independent frame references. This reference
consumer's readback cost is not a zero-copy presentation claim; the SDK's GPU
ReadPixels still returns zero. Retained-GPU checks reimport and reread actual
native storage rather than accepting cached snapshots as lifetime evidence.

Only the explicit `--developmental-unavailable` test-app option requests and
accepts unavailable filesystem enforcement. Without it the app still requires
data-writes-denied. Developmental hardware measurements do not establish
protected GPU acceptance. The deterministic source uses H.264 High/yuv420p,
not lossless High 4:4:4 Predictive; its receipt verifies profile and frame count.
That syntax check alone does not prove which decoder Chromium selected.

The virtual consumer selects the newest admitted picture without waiting for a
capture reference deadline. The native consumer
selects the latest retained eligible source picture and gives it one latch
opportunity before another source can replace it. At admission, a
picture superseded by another already-due picture can retire; future pictures
remain queued. The result counts these app-side retirements separately.
Eligibility uses the consumer's presentation target, not necessarily CPU submission time.
A picture beyond that target stays queued even when closer than the current picture;
missing pictures never advance a later visual event. An expected display
reference can also be later than its capture callback. Recording timestamps
each picture when the app admits it, including pictures never presented. It
uses the same app clock that timestamps the first admitted PCM packet; PCM
retains its sample positions rather than encoding packet delivery jitter. The app sends
timestamped raw BGRA to its FFmpeg child, which preserves frame PTS instead of
duplicating/skipping pictures to force a fixed frame rate. Muxing preserves the
relative first-picture/first-audio offset and does not truncate audio. Analysis
reads actual decoded picture timestamps and the audio track's starting timestamp.

The reference command `record <directory> [audio-delay-us]` wakes the virtual
presenter on picture arrival without another fixed display tick. The optional
argument may be omitted or zero. A nonzero value is rejected: audio delay is
no longer supported; live A/V is graded on actual presentation and playback.
Picture latency remains a measurement: a rolling median of virtual
admission-to-publication latency or native reference-to-feedback latency over
the last 120 pictures available before their native deadline. Late native
arrivals are counted separately. The app observes the Pulse stream's
playback position, write/read indices, sink latency and playing state before
submission instead of reconstructing device progress from a fixed FIFO delay.
Fresh write-position minus playback-position timing locates queued samples;
stopped streams use their raw sink/read/write timing. If the native device is
stopped with source bytes queued after underrun, the app explicitly starts
those bytes without waiting for another source packet to satisfy prebuffer.
That start changes neither buffer attributes nor sample positions/content.
Playback logs separately record PCM arrival, app dequeue, native write
duration and the before/after native device observations.
Playback retains copied timing values without packet leases and writes those
rows only after the native stream has drained. Formatting and filesystem writes
cannot stall its device deadline; timestamps still describe the original live
observations, not serialization time. All rows remain available after Finish,
and an evidence-write failure fails the run. The blocked-log regression in
`tools/tests/run_reference_playback_log.py` injects a 150 ms write/writev stall
into the standalone Player's playback log and checks PCM continuity, preserved
source frames and complete timing rows. It uses a private Pulse fixture, not
the user's desktop or a protected engine.
Native audio transport health is separate from timing-observation availability.
A healthy READY stream can temporarily have unavailable/corrupt timing indices;
that sample does not set the player's global failure flag. PCM continues through
the native writable FIFO without invented latency or retained observer waits.
The app retains timed operation/state/error/route/index diagnostics and invalid
clock brackets in `audio-observations.jsonl`. Monitor PCM is retained even when
its chunk cannot be mapped; those rows explicitly have `timing_valid:false` and
are excluded from timing calculations. Fresh observations resume audio grading.
The selected sink moving, suspending or disappearing produces an immediate
`output-unavailable` receipt, not a new sink selection or a recorder failure.
The runner ends collection with `screen or sound output went away at <time>`
and finalizes independent recording normally. Genuine native/protocol or I/O
errors still fail explicitly. Missing timing and display suppression cannot
silently excuse recorder gaps or change buffer requests, source references,
input endpoints or numeric gates.
`tools/tests/run_reference_hidden.py` exercises the actual Player, PCM, native
window and decoded recording under stopped/resumed synthetic compositor feedback,
one timing hole on a healthy stream and private sound-server loss. The protected
CPU guest integration also checks guest frame/PCM delivery and recorded pictures
during hidden time. These synthetic checks do not establish hardware acceptance.
Device FIFO delay is not a separate video clock. Existing buffers are not
resized, and generation transitions drain rather than flush submitted audio.
The reference consumer queues its events in a bounded ring drained by the
`alloy-event-log` thread. The runner tails `consumer-stream.log` from the run's
results directory. Media threads do not wait for that file or its reader. A
full ring drops new events; the final `log-receipt` reports `log_dropped`.
Presentation evidence is serialized after the presentation worker joins.
The opt-in Verify-only SDK diagnostics still flush on the SDK dispatch thread:
diagnostic mode may perturb timing; not for A/V acceptance. Release excludes it.

The playback writer does not wait for presentation or the session-clock
mapping. PCM arrival and Pulse writable space pace it. The rate matcher maps
Pulse's latency-adjusted playhead back to the source reference of the PCM now
playing. It corrects drift around the median source-to-playout latency from the
first second of live playback. Only a different sink or format can acquire a
new target; a shed, underrun, same-route restart or timestamp jump cannot.
The reference consumer stops on sink loss and does not reroute live. It
uses a 1 ms deadband and 100 ppm per ms beyond it, capped at +/-500 ppm, with
no integral term and no picture-based delay. When timing or clock mapping is
unavailable it writes at nominal rate. If the next source sample's projected
playout age (including audio already in Pulse) stays more than 50 ms over the
target for 200 ms, the writer sheds the oldest unsubmitted PCM back to the
original deadline. A native underrun is neither necessary nor sufficient.
The rule applies only within one contiguous live source run, not across source
gaps, source stops, generation changes or final draining.
Pulse's existing native queue is untouched. A 5 ms stereo crossfade from the
last submitted stereo value into the retained PCM smooths the splice without
replaying the omitted frames or changing the retained source timestamps.
This affects only live playback; SDK samples, the independent recording, device
clock, picture pacing, protection and acceptance limits are unchanged.

`live-audio-shed.jsonl` contains one `live-audio-shed` row per cut, and the
same fields are emitted in the consumer report, including interactive mode.
Both are deferred until Finish. Each row includes decision `app_us`, source `generation`,
`requested_shed_frames`, actual `shed_frames`, eligible app
`queue_frames_before`/`queue_frames_after`, and the
half-open source reference range `omitted_reference_start_us` to
`omitted_reference_end_us`. `first_retained_reference_us` identifies where the
splice resumes. The row also reports the pre/post setpoint and projected
latency, sink queue depth and resampler ratio. `playback.jsonl` retains the
setpoint at every write. `underflow_app_us` and `underflow_index` (bytes) are present
only if a Pulse stop was independently confirmed at the cut. `playback_source_audio_frames` and `playback_live_shed_frames`
are cumulative at the decision. On a healthy, drained run the final totals in
`result.json` sum to `source_audio_frames`; shed frames are never counted as
submitted. Playback timing rows use the first actually submitted frame's
reference, including when it starts partway through a source packet. A cut is
not an exemption from monitored A/V or recorded-source checks.

Recording uses every packet's session reference, not its first timestamp plus
sample counts. References are whole microseconds, so a packet less than one
sample early is contiguous. Positive timestamp gaps become reported silence;
overlapping references of a full sample or more fail explicitly instead of
silently skipping source samples. The
result records zero picture holdback and audio delay, measured picture
latency observations, source audio frames and inserted gap frames.
These scheduling semantics do not themselves establish latency acceptance.
`tools/tests/run_reference_audio_quantization.py` builds and runs the actual
Player with synthetic CPU pictures and recognizable PCM on a private Pulse sink.
It checks successful Finish, byte-exact source and muxed PCM, and full playback
delivery at exact and microsecond-quantized boundaries, with independent true
gap and overlap controls. It uses the named build-guest workspace validation;
it is not engine or hardware acceptance.

Native Wayland mode uses the feedback-owned next presentation opportunity, wakes on
source arrival/deadlines independently of repaint callbacks, and measures picture
latency only when the compositor reports presentation, not when a CPU framebuffer
is published. The audio correction and unchanged buffer requests are shared.

The reference player owns its last successful session-clock mapping independently
of recording startup. It retains samples received before `record` and during
native device preparation, then applies the latest sample atomically when
publishing the new recording State. A navigation-cancelled exchange (generation
zero) does not erase that earlier mapping. Picture selection still uses the
mapping. The PCM writer uses it when available to measure playout latency,
but never waits for it.
`tools/tests/run_reference_clock_startup.py` exercises the actual Player with
64 PCM leases, samples before/during/after startup or no sample at all, and a
cancelled exchange; it verifies every source sample drains.

The numbered source has original 1920x1080, 60 fps video with a binary frame ID,
timestamped flash/beep pulses and a quiet carrier to keep audible-state capture
active. The CPU A/V fixture puts a quiet audio ID before each beep. The analyzer
requires a decodable ID for every observed onset, including a beep cut short at
shutdown. It joins cues by ID, grading live virtual framebuffer publication
against monitored playback and saved-picture PTS against byte-exact recorded
PCM. Both gates in this separate CPU probe retain the 40 ms offset and 20 ms
drift limits. The old matching and reconstructed compositor-based file
measurements are kept for comparison, not for acceptance. The driver also
verifies decoded picture identities and PTS.
Virtual endpoints are reference consumers, not a laptop display/speaker latency
or performance guarantee. No measurements are claimed by this document.

The CPU probes below run in the assigned `alloy-gm-m4` DigitalOcean guest, workspace
`/home/builder/work/alloy`, disk TMPDIR `/home/builder/work/tmp`. The PCM bring-up
and A/V commands are:

```sh
python3 repo/tools/guest_media_probe.py --out src/out/Verify_Alloy --check pcm --seconds 10 --evidence evidence/guest-mode/m4/pcm-source-01
python3 repo/tools/guest_media_probe.py --out src/out/Verify_Alloy --check av-input --seconds 1800 --evidence evidence/guest-mode/m4/cpu-av-01
```

Protected GPU acceptance still waits for its named hardware/lock route. This slice does not change storage
policy or production request logging and does not provide microphone/camera,
native integration, physical-device performance or macOS/Windows parity.
