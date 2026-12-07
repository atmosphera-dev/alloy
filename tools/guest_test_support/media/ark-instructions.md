# Alloy M4 hardware test on ark

## Try click feel by hand

1. From the unpacked bundle in a Wayland terminal, run `./run-guest-test --interactive`.
2. Click the buttons and draw dots on the canvas; try both single clicks and quick bursts.
3. Type in the text field and scroll the list. Ctrl+C and Ctrl+V work with other apps through the system clipboard. Desktop clipboard managers may keep history outside Alloy's control, so use non-sensitive sample text.
4. The corner shows click-to-screen time; add a quoted URL after `--interactive` to try your own page, where it shows a next-frame estimate instead.
5. Close the window and tell us how it felt. The terminal prints the path to your short summary; there is no pass or fail.

From the unpacked bundle in a Wayland terminal, run `./run-guest-test`.

The full run takes about **35-40 minutes when the screen stays on**, including
recording finalization and analysis. It collects **30 minutes of valid
presentation time**, extending through hidden, asleep or locked intervals, with
a **hard cap of 60 wall minutes of collection** across the invocation. Normal
recording finalization and cleanup follow collection. The terminal prints valid
minutes so far every minute. If the cap is reached first it reports
`insufficient valid coverage`, the valid minutes and all invalid intervals.

The test changes no idle, lock, display, default-audio, routing or volume settings
and does not keep the screen awake. Guest playback and independent recording
continue while presentation is suppressed. Those intervals remain in the raw
results but do not enter live A/V, input or presentation-rate grading. Grading
resumes when presentation returns. Recording checks include the entire recording.
Ordinary short missed refreshes remain measured failures, not invalid exclusions.

If the selected sound output is lost or moves, collection stops with
`screen or sound output went away at <time>`, retaining the data and finalizing
the recording. It never silently selects another output. A temporary missing
audio timing observation alone does not stop healthy PCM or recording; its
affected timing interval is explicitly invalid. Genuine I/O/protocol failures
still fail the run.

Ctrl-C retains partial evidence and uses the existing owned-process and RAM
cleanup. Do not force-kill the terminal while it is finalizing. Results remain
under `$XDG_STATE_HOME/alloy-guest-test/results/` (by default
`~/.local/state/alloy-guest-test/results/`). Each stage includes every input probe with
commit and physical presentation endpoints, identities and invalid/missing flags.
Probes check the order from accepted dispatch to the matching changed frame,
commit and presented feedback. Click latency is reported, not graded.
