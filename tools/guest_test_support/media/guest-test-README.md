# Alloy guest hardware test

Unpack into a new directory with `tar --zstd -xf /path/to/alloy-guest-test-<commit>.tar.zst`.
From that directory, run `./run-guest-test --interactive` to try clicking,
typing, scrolling and copy/paste. Close the test window when done.

Run `./run-guest-test` for the full test: a short check, then 30 minutes of
valid playback, plus time to finish the recording and analysis. Keep the
test window visible and the screen on; the runner does not prevent sleep.

Requires x86-64 Linux with Landlock ABI 3 or newer, a Wayland desktop, a usable
DRM GPU render node, Python 3.11+, `pactl`, and a real default ALSA sound output
on local PipeWire or PulseAudio. The full test also needs `ffmpeg` and `ffprobe`.
On a multi-GPU machine, use `--render-node /dev/dri/renderDN` to pick the device.

Results go to `$XDG_STATE_HOME/alloy-guest-test/results` (default:
`~/.local/state/alloy-guest-test/results`).
