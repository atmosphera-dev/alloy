# Alloy guest hardware test

Unpack from a directory where you want the new `alloy-guest-test/` folder:

```sh
tar --zstd -xf /path/to/alloy-guest-test-<commit>.tar.zst
cd alloy-guest-test
./run-guest-test --dry-run
```

From that folder, run `./run-guest-test --interactive` to try clicking,
typing, scrolling and copy/paste. Close the test window when done.

Run `./run-guest-test` for the full test: a short check, then 30 minutes of
valid playback, plus time to finish the recording and analysis. Keep the
test window visible and the screen on; the runner does not prevent sleep.

The live A/V check compares when pictures reach the screen with when audio
plays. The limits are 40 ms of offset and 20 ms of drift. The file's offset
and drift are reported as `recorded_av` in `result.json` and do not affect the
verdict: file timestamps say when media reached the app, not when you saw or
heard it. The recording still has to pass its own checks, including picture
count and order, PCM frame counts, no recorder gaps, successful encoding and
muxing, preserved picture timestamps, and full-run duration.

The runner requires protected DMA-BUF pictures when it selects a usable GPU
render node. With no usable node, it requests protected shared-memory CPU
pictures instead. Only the app presenter connects to your Wayland session.
If GPU capture fails during a run, the guest can send shared-memory pictures
while it recovers, then return to DMA-BUF pictures. The startup GPU capability
does not change. Repeated failures keep the session on shared-memory pictures.
The dry run checks the package, not GPU or audio hardware.

Requires x86-64 Linux with Landlock ABI 3 or newer, a Wayland desktop,
Python 3.11+, `pactl`, and a real default ALSA sound output
on local PipeWire or PulseAudio. The full test also needs `ffmpeg`, `ffprobe`
and `libatomic.so.1` (the `libatomic1` package on Debian/Ubuntu).

Each measured stage preallocates `grading-receipts.bin` in its results directory.
The runner uses its committed records live for coverage and input, then checks
the complete file after shutdown before grading. Keep this file with the raw
PCM and recordings. `consumer.log`, `consumer-stream.log` and the app JSON
sidecars are diagnostic, not alternate grading inputs. Missing or damaged
receipts invalidate grading; a full receipt file reports `receipt capacity
exhausted`. Run `2026-12-11_232235-wsy11suu` cannot be regraded: the dropped
PCM receipts from that run were never written.
Use `--render-node /dev/dri/renderDN` to require a specific render node instead
of letting the runner choose one.

Results go to `$XDG_STATE_HOME/alloy-guest-test/results` (default:
`~/.local/state/alloy-guest-test/results`).

## Desktop impact on native Wayland

From a normal niri session on the monitor to measure, run:

```sh
./run-guest-test --desktop-impact 60
```

This opens a fixed 96x64 probe window for three 60-second measurements: idle
(probe alone), Alloy with video and sound but no recording, then Alloy with
recording. Startup and drain are outside the measured intervals. Keep both
windows visible on the same output, with the same workspace, monitor and
refresh settings throughout; do not resize or switch workspaces during the
run. Niri floats fixed-height windows by default; a rule forcing the probe into
a tile can alter the Alloy window geometry.

Keep `summary.json` and all three per-phase `probe.jsonl` logs. Missed refreshes
are gaps in the probe's trustworthy hardware sequence, not proof of a whole
desktop or cursor stall. No usable hardware sequence is reported as unavailable,
not zero. Commit-to-present uses the compositor's reported presentation clock;
the summary distinguishes hardware timestamp samples. This diagnostic is not
sustained media acceptance and cannot grade desktop impact in a nested session.
