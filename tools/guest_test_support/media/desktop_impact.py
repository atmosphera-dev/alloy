# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Analyze the tiny Wayland probe, without inferring KMS timing from callbacks."""
import json
import math

PHASES = ('idle', 'display-only', 'full')
PROBE = 'alloy_desktop_impact_probe'
NS = 1_000_000_000
HW_SEQUENCE = 0x1 | 0x4  # VSYNC | HW_COMPLETION, presentation-time.xml


def distribution(values):
    ordered = sorted(values)
    def percentile(p):
        return ordered[math.ceil(p * len(ordered)) - 1] if ordered else None
    return dict(samples=len(ordered), p50_ns=percentile(.50), p95_ns=percentile(.95),
                p99_ns=percentile(.99), max_ns=ordered[-1] if ordered else None)


def summarize(rows):
    start, = (row for row in rows if row['event'] == 'start')
    end, = (row for row in rows if row['event'] == 'end')
    first, stop = start['mono_ns'], start['end_mono_ns']
    if not first < stop <= end['mono_ns']:
        raise ValueError('Incomplete desktop-impact phase interval.')
    seconds = (stop - first) / NS
    commits = {row['id']: row for row in rows if row['event'] == 'commit' and
               first <= row['commit_mono_ns'] < stop}
    previous = None
    presented = set()
    discarded = set()
    callbacks = set()
    output_modes = {}
    outputs = set()
    clocks = set()
    latency = []
    pairs = missed = untrusted = discontinuities = hardware_clock = sequence_span = 0
    for row in rows:
        event = row['event']
        if event == 'output-mode':
            output_modes[row['output']] = (row['width'], row['height'], row['millihz'])
        if event == 'global-removed':
            output_modes.pop(row['global'], None)
            if previous and row['global'] == previous[0]:
                previous = None
                discontinuities += 1
        if event in ('clock', 'start') and previous:
            previous = None
            discontinuities += 1
        if event == 'callback' and row['id'] in commits:
            callbacks.add(row['id'])
        if event == 'discarded' and row['id'] in commits:
            discarded.add(row['id'])
        if event != 'presented' or row['id'] not in commits:
            continue
        commit = commits[row['id']]
        if row['id'] in presented:
            raise ValueError('Duplicate desktop-impact feedback.')
        presented.add(row['id'])
        output = row['output']
        mode = output_modes.get(output, ())
        outputs.add((output, mode))
        clocks.add(row['clock_id'])
        # The first hardware timestamp, not receipt time, is compared to a
        # commit sampled directly on that same clock. Keep synthetic latencies
        # as reported but identify clock provenance independently.
        at = row['present_sec'] * NS + row['present_nsec']
        same_clock = row['clock_id'] == commit['clock_id']
        valid_time = same_clock and 0 <= row['present_nsec'] < NS and at >= commit['commit_ns']
        if valid_time:
            latency.append(at - commit['commit_ns'])
            hardware_clock += bool(row['flags'] & 0x2)
        trustworthy = valid_time and output and row['sequence'] > 0 and (row['flags'] & HW_SEQUENCE) == HW_SEQUENCE
        if not trustworthy:
            previous = None
            untrusted += 1
            continue
        current = (output, mode, row['clock_id'], row['id'], at, row['sequence'])
        if previous:
            if current[:3] == previous[:3] and all(a > b for a, b in zip(current[3:], previous[3:])):
                pairs += 1
                missed += current[-1] - previous[-1] - 1
                sequence_span += at - previous[-2]
            else:
                discontinuities += 1
        previous = current
    return dict(measured_seconds=seconds, start_mono_ns=first, end_mono_ns=stop, commits=len(commits),
                presented=len(presented), callbacks=len(callbacks), discarded=len(discarded),
                pending=len(commits.keys() - presented - discarded),
                outputs=[dict(global_id=output, mode=list(mode)) for output, mode in sorted(outputs)],
                presentation_clock_ids=sorted(clocks), sequence_pairs=pairs,
                sequence_untrusted=untrusted, sequence_discontinuities=discontinuities, sequence_span_ns=sequence_span,
                missed_refreshes=missed if pairs else None,
                missed_refreshes_per_minute=missed * 60 / seconds if pairs else None,
                commit_to_present=dict(distribution(latency), hardware_clock_samples=hardware_clock))


def read_receipt(path):
    with path.open() as stream:
        return summarize([json.loads(line) for line in stream])


def comparison_issues(stages):
    if tuple(stages) != PHASES or any(not stage['passed'] for stage in stages.values()):
        return ['Some phases did not complete.']
    probes = [stage['desktop_impact'] for stage in stages.values()]
    issues = []
    if any(not probe['sequence_pairs'] for probe in probes):
        issues.append('No increasing hardware presentation sequence in one or more phases.')
    if any(len(probe['outputs']) != 1 or not probe['outputs'][0]['global_id'] or
           probe['outputs'] != probes[0]['outputs'] for probe in probes):
        issues.append('Probe output or mode was not stable across phases.')
    elif any(stage['load_outputs'] != [probes[0]['outputs'][0]['global_id']]
             for phase, stage in stages.items() if phase != 'idle'):
        issues.append('Alloy and the probe did not consistently present on the same output.')
    if any(probe['presentation_clock_ids'] != probes[0]['presentation_clock_ids'] or
           len(probe['presentation_clock_ids']) != 1 for probe in probes):
        issues.append('Probe clock was not stable across phases.')
    display, full = (stages[phase]['load_geometry'] for phase in PHASES[1:])
    if len(display) != 1 or display != full:
        issues.append('Alloy window geometry was not stable across load phases.')
    return issues
