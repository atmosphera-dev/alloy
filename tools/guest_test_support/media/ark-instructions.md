# Alloy M4 hardware test on ark

From a terminal in your existing niri session, run `./run-ark-media-test`.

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
under `results/<local timestamp>/`. Each stage includes every input probe with
commit and physical presentation endpoints, identities and invalid/missing flags.
Thresholds and the physical-presentation input gate are unchanged.
