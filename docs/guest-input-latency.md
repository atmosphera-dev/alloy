<!-- SPDX-FileCopyrightText: 2026 Alex Indigo -->
<!-- SPDX-License-Identifier: LGPL-3.0-or-later -->
# Guest click-to-screen diagnostics

The ark acceptance bundle accepts `--input-probes 100` for an explicitly labelled
diagnostic short. It never starts sustained acceptance or claims full acceptance.
After five seconds of startup, it sends 100 probes with deterministic 413-509 ms
phase-spreading intervals. The normal acceptance cadence remains five seconds.
Both modes use the same public pointer path, source response pixels, original
source references, native commits and actual presentation-feedback endpoints.

Audio, independent recording, numeric gates and owned cleanup remain enabled.
A diagnostic population check requires at least the requested number of valid
physical observations. Every missing or visibility-invalid probe remains in
input-probes.jsonl; it is not silently treated as a fast response. Report both
input-endpoints.json distributions, not the commit endpoint as screen latency.

The page/BeginFrame/capture investigation uses a separately recorded diagnostic
page with bracketed page-clock exchanges. A requestAnimationFrame timestamp or
Viz expected-display-time-minus-interval estimate is not a native renderer
BeginFrame receipt. Keep that qualification in stage comparisons.

Build and test this tooling inside the assigned cloud guest. Only the explicitly
authorized ark short measurements run on the physical host. Keep the reference
window visible; do not wake/unlock or change desktop/audio settings. A plain
Brave comparison and a full sustained ark run require separate user approval.
