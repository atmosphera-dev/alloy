# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import copy
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, call, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import ark_media_test as runner
from guest_test_support.media import desktop_impact as impact


def rows(samples, seconds=30):
    """One-second spacing on the commit clock, distinct monotonic boundaries."""
    result = [dict(event='start', mono_ns=10, end_mono_ns=10 + seconds * impact.NS)]
    for index, fields in enumerate(samples, 1):
        commit = dict(event='commit', id=index, commit_mono_ns=index * 10, commit_ns=index * impact.NS,
                      clock_id=7)
        result.append(commit)
        if fields is not None:
            result.append(dict(dict(event='presented', id=index, clock_id=7, output=3,
                                    present_sec=index, present_nsec=500, sequence=index, flags=7), **fields))
    return [*result, dict(event='end', mono_ns=10 + seconds * impact.NS + 1000)]


class DesktopImpactTests(unittest.TestCase):
    def test_counts_only_sequence_deltas_and_normalizes_over_phase(self):
        summary = impact.summarize(rows([dict(sequence=n) for n in (399, 400, 405, 407)]))
        self.assertEqual(summary['missed_refreshes'], 5)
        self.assertEqual(summary['sequence_pairs'], 3)
        self.assertEqual(summary['sequence_span_ns'], 3 * impact.NS)
        self.assertEqual(summary['missed_refreshes_per_minute'], 10)
        self.assertEqual(impact.summarize(rows([{}, {}]))['missed_refreshes'], 0)

    def test_winit_missing_sequence_not_zero_but_timestamps_are_preserved(self):
        summary = impact.summarize(rows([dict(sequence=0, flags=0), dict(sequence=0, flags=0)]))
        self.assertIsNone(summary['missed_refreshes'])
        self.assertEqual(summary['commit_to_present'], dict(samples=2, p50_ns=500, p95_ns=500,
                                                            p99_ns=500, max_ns=500, hardware_clock_samples=0))

    def test_does_not_bridge_discontinuities(self):
        for breaking in (dict(output=4), dict(clock_id=8), dict(flags=3), dict(flags=6),
                         dict(sequence=0), dict(sequence=99), dict(sequence=100), dict(present_sec=1)):
            with self.subTest(breaking=breaking):
                summary = impact.summarize(rows([dict(sequence=100), dict(dict(sequence=102), **breaking),
                                                 dict(sequence=104), dict(sequence=105)]))
                # Output movement and untrusted rows cannot bridge two gaps.
                # A counter/timestamp reset re-anchors, but cannot itself add a gap.
                self.assertIn(summary['sequence_pairs'], (1, 2))
                self.assertEqual(summary['missed_refreshes'],
                                 103 - breaking['sequence'] if breaking.get('sequence') in (99, 100) else 0)

    def test_never_uses_receipt_time_or_invalid_clock_for_latency(self):
        summary = impact.summarize(rows([dict(present_nsec=100, receive_mono_ns=888_888),
                                         dict(present_nsec=900, flags=5), dict(clock_id=6),
                                         dict(present_nsec=impact.NS), dict(present_sec=4)]))
        self.assertEqual(summary['commit_to_present'], dict(samples=2, p50_ns=100, p95_ns=900,
                                                            p99_ns=900, max_ns=900, hardware_clock_samples=1))

    def test_bounds_commits_excludes_warmup_and_keeps_discard_pending(self):
        trace = rows([{}, None, None, {}])
        trace.insert(1, dict(event='commit', id=0, commit_mono_ns=9))
        trace.insert(2, dict(event='presented', id=0))
        trace.insert(-1, dict(event='discarded', id=2))
        trace.insert(-1, dict(event='callback', id=1))
        trace.insert(-1, dict(event='commit', id=5, commit_mono_ns=trace[0]['end_mono_ns']))
        summary = impact.summarize(trace)
        self.assertEqual([summary[key] for key in ('commits', 'presented', 'discarded', 'pending', 'callbacks')],
                         [4, 2, 1, 1, 1])
        self.assertEqual(summary['missed_refreshes'], 2)

    def test_comparisons_require_same_output_and_geometry(self):
        probe = impact.summarize(rows([{}, {}]))
        stages = {phase: dict(passed=True, desktop_impact=copy.deepcopy(probe),
                              load_outputs=[3], load_geometry=[[981, 1117, 1]]) for phase in impact.PHASES}
        self.assertEqual(impact.comparison_issues(stages), [])
        stages['full']['load_geometry'].append([1920, 1080, 1])
        stages['full']['load_outputs'] = [4]
        self.assertEqual(len(impact.comparison_issues(stages)), 2)

    def test_runner_orders_phases_and_does_not_start_after_failure(self):
        args = (Path('/bundle'), Path('/results'), 60, {}, None)
        for failed in (False, True):
            stages = {}
            with patch.object(runner.os, 'access', return_value=True), patch.object(runner, 'run_stage',
                    side_effect=[dict(passed=True), dict(passed=not failed), dict(passed=True)]) as stage:
                runner.run_desktop_impact(*args, stages)
            phases = impact.PHASES[:2] if failed else impact.PHASES
            self.assertEqual(tuple(stages), phases)
            self.assertEqual(stage.call_args_list, [call(*args[:2], name, *args[2:], desktop_impact_mode=True)
                                                    for name in phases])

    def test_desktop_picture_requires_a_fresh_source_update_after_the_playing_title(self):
        title = dict(event='title', thread=1, document=4, title='M4_MEDIA_PLAYING')
        arrival = dict(event='frame-arrival', thread=2, document=4, generation=5,
                       sequence=8, reference_us=128_000)
        presented = dict(event='presentation-feedback', thread=3, document=4, generation=5,
                         picture_sequence=8, source_update=True, app_us=22_000)
        client = runner.MediaClient.__new__(runner.MediaClient)
        client.pump = Mock(side_effect=AssertionError('The matching event is already buffered.'))
        client.events = [title.copy(), dict(arrival, sequence=6), dict(presented, picture_sequence=6),
                         title, dict(arrival, document=3), dict(presented, document=3),
                         dict(presented, picture_sequence=7, source_update=False), arrival, presented]
        for needs_presentation, expected in ((False, arrival), (True, presented)):
            with self.subTest(presented=needs_presentation):
                self.assertIs(runner.wait_for_desktop_picture(client, title, 1, presented=needs_presentation),
                              expected)

    def test_interrupt_kills_and_reaps_probe_and_retains_log(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            process = Mock(spec=subprocess.Popen)
            process.poll.return_value = None
            client = Mock()
            client.pump.side_effect = KeyboardInterrupt
            with patch.object(runner.subprocess, 'Popen', return_value=process):
                with self.assertRaises(KeyboardInterrupt):
                    runner.run_desktop_probe(root, root, {}, 60, client)
            process.kill.assert_called_once_with()
            process.wait.assert_called_once_with(timeout=10)
            self.assertTrue((root / 'probe.jsonl').is_file())

    def test_geometry_keeps_only_last_prelaunch_and_in_phase_changes(self):
        events = [dict(event='window-configure', app_us=at, width=width, height=64, scale=1)
                  for at, width in ((0, 70), (1, 73), (2, 73), (3, 80), (4, 73), (5, 90))]
        self.assertEqual(runner.load_geometry(events, dict(start_mono_ns=2000, end_mono_ns=5000)),
                         [[73, 64, 1], [80, 64, 1]])
