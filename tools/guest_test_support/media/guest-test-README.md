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

This build explicitly uses protected shared-memory CPU pictures: GPU pictures
are unavailable because the guest has no display-less allocator. Only the app
presenter connects to your Wayland session. This is not GPU acceptance.

Requires x86-64 Linux with Landlock ABI 3 or newer, a Wayland desktop,
Python 3.11+, `pactl`, and a real default ALSA sound output
on local PipeWire or PulseAudio. The full test also needs `ffmpeg` and `ffprobe`.
`--render-node /dev/dri/renderDN` only records optional device inventory; the
guest does not use it.

Results go to `$XDG_STATE_HOME/alloy-guest-test/results` (default:
`~/.local/state/alloy-guest-test/results`).
