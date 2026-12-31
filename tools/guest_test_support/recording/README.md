# T1000 windowless recording proof

Run `run.py --out <Verify_Alloy> --evidence <new-workspace-evidence-dir>` in
the Alloy build VM. This uses the translated SDK, M4's app-side recorder and
private PulseAudio service, and FFmpeg/ffprobe. It writes `attempts.json`
beside `app/`, which contains `recording.mkv`, `overlay.jsonl` and the M4
recorder receipts. Recheck a recording using
`verify_overlay.py <evidence-dir>/app --attempts <evidence-dir>/attempts.json`.

## Overlay schema: `alloy-t1000-overlay-v1`

Each UTF-8 line is one JSON object. The first row is `type: "clock"` and
declares `schema`, `clock: "app-monotonic-us"`, and `origin_app_us`. The
origin is the earlier of M4's video and audio admissions and corresponds
to Matroska time zero. Integers suffixed `_us` are microseconds. The header
also gives `session_offset_us` (session time minus app time),
`uncertainty_us`, and `clock_generation` from the SDK clock sample.

* `interaction` rows are in SDK view-local `id` order. `view`, `document`,
  `generation` and `surface` identify the original target. Surface `0` is
  the main view; `1` is the popup surface even when a request to it was
  rejected. `source`, `kind`, `details` and `outcome` are the original
  SDK receipt fields. Coordinates in `details` are DIPs. `capture_us` is
  the raw app timestamp and `dispatch_us` is the raw session timestamp.
  `time_us` and `dispatch_time_us` are their respective offsets from the
  movie origin; `dispatch_time_us` is null if dispatch was never observed.
  Menu decisions also have `menu_point`, the `[x, y]` of the native menu
  request named by `details.request`.
* `pcm-gap` rows identify a deliberately omitted packet by `view`,
  `document`, `sequence`, `reference_us` (session time) and `frames`
  (source samples per channel). `time_us` is the affected PCM sample's
  position on the movie clock. `reason` is `"injected-app-omission"`.
  The recorder pads these omissions with silence; the verifier checks
  their exact size and position in decoded PCM.
* `recorder-loss` rows carry M4's `kind` and any `reason` for unexpected
  recorder admission loss. They fail this acceptance fixture.

The page's pixel strip and tones change in response to trusted DOM events
and observed editor, scroll and button state. The page never receives the
overlay or expected SDK IDs. The driver separately records submitted IDs
and the expected page effects. The verifier joins them to decoded
Matroska pictures and PCM. It checks a rejected popup action and a
cancelled native menu leave their corresponding page state unchanged.
The audio-start click has its own visible and audible marker; steady-state
A/V sync grading starts with the next action.

Sound may be at most 40 ms from its picture at each graded tone, and that
distance may move by at most 20 ms from the first to the last one. A tone
starts where a 10 ms window is mostly that tone; the window moves by 1 ms and
then by samples, which finds the start to within 2 ms. The page
also paints a counter of its animation frames. Chromium sometimes shows the
page one frame later than usual and catches up again; the counter then steps
unlike the display times in `recorded.jsonl`. One such frame between the
first and the last graded tone is taken out of the 20 ms comparison and
reported as `page_frames_gained` (-1, 0 or 1). Two or more are refused, and
so is a counter that repeats or runs backwards. The 40 ms limit always
applies to the measured distance.

The overlay is explicit app output and contains synthetic text from the
fixture. It does not change Alloy's interaction retention or set a
redaction policy for other apps.
