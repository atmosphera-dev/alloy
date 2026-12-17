# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from array import array
from fractions import Fraction
import json
import math
from pathlib import Path
import sys
import tempfile
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from guest_test_support.media.analyze import (has_picture_identity, input_latency, legacy_recording_metrics,
    live_numbered_metrics, monitor_beeps, numbered_metrics, observed_flashes, pair, pair_live_cues, pulse_samples,
    presentation_references, read_av_metric)
from guest_test_support.media import analyze, numbered_av


class MediaAnalysisTests(unittest.TestCase):
    def test_decoded_numbered_frames_can_repeat_but_cannot_go_backwards(self):
        analyze.require_monotonic_frame_numbers([0, 0, 1, 3, 5])
        with self.assertRaisesRegex(ValueError, 'go backwards'):
            analyze.require_monotonic_frame_numbers([0, 3, 2])

    def test_picture_identity_selection_keeps_valid_unnumbered_rows(self):
        unnumbered = dict(numbered=False, flash=False)
        numbered = dict(numbered=True, number=30, flash=True)
        pictures = [unnumbered, dict(identity_missing=True), numbered]
        self.assertEqual(list(filter(has_picture_identity, pictures)), [unnumbered, numbered])

    def test_cpu_response_cannot_belong_to_a_probe_before_the_next_click(self):
        events = [dict(event='click-queued', capture_us=at) for at in (1, 20, 40, 70)]
        pictures = [dict(app_us=at, response=response) for at, response in
                    ((10, False), (40, True), (50, True), (75, False))]
        pictures.insert(2, dict(app_us=45, identity_missing=True))
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'presented.jsonl').write_text(''.join(json.dumps(row) + '\n' for row in pictures))
            self.assertEqual(input_latency(events, root)['values'], [0, 5])
            self.assertEqual(input_latency(events, root, [(20, 39), (40, 60)])['values'], [0])

    def test_early_presentation_is_checked_against_source_and_clock_bound(self):
        pictures = [dict(app_us=1010, reference_app_us=1000, mapping_uncertainty_us=2),
                    dict(app_us=2012, reference_app_us=2000, mapping_uncertainty_us=3)]
        result = presentation_references(pictures)
        self.assertTrue(result['passed'])
        self.assertEqual(result['min_reference_margin_us'], 8)
        pictures[-1]['app_us'] = 2002
        result = presentation_references(pictures)
        self.assertFalse(result['passed'])
        self.assertEqual(result['early_presentations'], 1)
        self.assertEqual(result['min_reference_margin_us'], -1)

    def test_missing_reference_is_not_an_assumed_due_picture(self):
        with self.assertRaises(AssertionError):
            presentation_references([])
        with self.assertRaises(KeyError):
            presentation_references([dict(app_us=10, mapping_uncertainty_us=1)])

    def test_flash_beep_offset_and_drift_remain_distinct(self):
        audio = list(range(0, 42, 2))
        video = [t + .012 for t in audio]
        result = pair(video, audio)
        self.assertAlmostEqual(result['max_abs_offset_us'], 12000)
        self.assertAlmostEqual(result['drift_change_us'], 0)
        moving = pair([t + .012 + t * .0005 for t in audio], audio)
        self.assertGreater(moving['drift_change_us'], 10000)

    def test_missing_wave_or_unpaired_video_is_not_a_pass(self):
        with self.assertRaises(AssertionError):
            pair([0, 2, 4], [])
        with self.assertRaises(AssertionError):
            pair([0, 2, 4, 6, 8, 10], [1, 3, 5, 7, 9, 11])

    def test_carrier_cycles_are_one_pulse_not_many_beeps(self):
        samples = array('f', [0]) * 3000
        for start in (10, 1010, 2010):
            for index in range(start, start + 20, 2):
                samples[index] = .5
        self.assertEqual(pulse_samples(samples, rate=500), [10, 1010, 2010])

    def test_source_coverage_not_last_beep_bounds_eof_flashes(self):
        moments = [(float(i), i % 2 == 0) for i in range(23)]
        flashes, excluded = observed_flashes(moments, 0, 21.999)
        self.assertEqual(excluded, [22.0])
        self.assertEqual(flashes[-1], 20.0)
        beeps = [float(i) for i in range(0, 22, 2)]
        self.assertEqual(pair(flashes, beeps)['max_abs_offset_us'], 0)

    def test_missing_beep_inside_observed_interval_still_fails(self):
        moments = [(float(i), i % 2 == 0) for i in range(23)]
        flashes, excluded = observed_flashes(moments, 0, 23)
        self.assertEqual(excluded, [])
        for missing in (6, 12, 22):
            with self.subTest(missing=missing), self.assertRaises(AssertionError):
                pair(flashes, [float(i) for i in range(0, 24, 2) if i != missing])

    def test_flash_already_active_before_audio_is_not_a_new_onset(self):
        flashes, excluded = observed_flashes([(0, True), (1, True), (2, False), (3, True)], 1, 4)
        self.assertEqual(flashes, [3])
        self.assertEqual(excluded, [0])

    def test_audio_identity_is_in_the_waveform_not_its_arrival_time(self):
        onset = 9000
        samples = array('f', [0]) * onset
        for i in range(onset - 6600, onset - 240):
            t = 2 * math.pi * i / 48000
            samples[i] = .026 * sum(math.sin(t * frequency)
                                    for frequency in numbered_av.cue_frequencies(713))
        # The saved file ends immediately after the first audible sample.
        samples.append(.75)
        self.assertEqual(numbered_av.beep_cues(samples, 1), [(713, onset)])

    def test_uncodable_onset_is_never_omitted_even_at_eof(self):
        with self.assertRaisesRegex(AssertionError, 'undecodable beep onset at sample 9000'):
            numbered_av.beep_cues(array('f', [0]) * 9000 + array('f', [.75]), 1)

    def test_monitor_beeps_uses_only_the_containing_valid_audio_observation(self):
        timing = [dict(first_sample=0, first_app_us=1000000, frames=480),
                  dict(first_sample=600, first_app_us=1012500, frames=480, timing_valid=False),
                  dict(first_sample=1080, first_app_us=1022500, frames=480)]
        self.assertEqual(list(monitor_beeps(timing, [(1, 48), (2, 479), (3, 480), (4, 600),
                                                    (5, 1128), (6, 1560)])),
                         [(1, 1.001), (2, (1000000 + 479 / .048) / 1000000), (5, 1.0235)])

    def test_numbered_metrics_retains_observed_flash_when_onset_is_undecodable(self):
        result = numbered_metrics([(30, True, .5)], array('f', [0]) * 18000, [9000],
                                  lambda _: .5, (0, 1))
        self.assertIsNone(result['av'])
        self.assertIn('undecodable beep onset', result['error'])
        self.assertEqual(result['flash_cues'], [(0, .5)])

    def test_read_av_metric_reports_a_pairing_failure_without_losing_the_other_lane(self):
        self.assertEqual(read_av_metric(pair, [], [])['av'], None)
        result = read_av_metric(pair, list(range(0, 20, 2)), list(range(0, 20, 2)))
        self.assertEqual(result['av']['max_abs_offset_us'], 0)

    def test_legacy_recording_metrics_rebuilds_reference_pts_on_the_same_pixels(self):
        supplied = [dict(reference_us=1_000_000, ready_app_us=10_000_000)]
        decoded = [(None, 0, False)]
        for cue in range(10):
            ref = 1_002_000 + cue * 2_000_000 + (17_000 if cue >= 5 else 0)
            supplied += [dict(reference_us=ref), dict(reference_us=ref + 16_667)]
            decoded += [(cue, 99, True), (cue, 100, False)]
        samples = [cue * 2 * 48_000 for cue in range(10)]
        result = legacy_recording_metrics(supplied, decoded, samples, 20 * 48_000, 1_000_000,
                                          Fraction(1, 1000), Fraction(1, 1000))
        self.assertAlmostEqual(result['first_offset_us'], 2000)
        self.assertAlmostEqual(result['drift_change_us'], 17000)

    def test_exact_identity_exposes_real_phase_step_and_never_uses_nearest_beep(self):
        flashes = [(n, 2 * n + .012 + (.033 if n >= 5 else 0)) for n in range(9)]
        beeps = [(n, 2 * n) for n in range(9)]
        result = numbered_av.pair_cues(flashes, beeps, (0, 18))
        self.assertAlmostEqual(result['drift_change_us'], 33000)
        self.assertAlmostEqual(result['max_abs_offset_us'], 45000)
        wrong = [(77 if n == 6 else n, t) for n, t in beeps]
        with self.assertRaisesRegex(AssertionError, 'unpaired flash ID'):
            numbered_av.pair_cues(flashes, wrong, (0, 18))

    def test_live_identity_join_keeps_offsets_larger_than_cue_spacing(self):
        flashes = [(0, .5), (1, 2.5), (2, 4.5), (3, 6.5), (4, 8.5)]
        beeps = [(cue, at + 2.125) for cue, at in flashes]
        result = pair_live_cues(flashes, beeps, (0, 13), [(0, 13_000_000)])
        self.assertEqual(result['av']['cue_ids'], [3, 4])
        self.assertEqual(result['av']['max_abs_offset_us'], 2_125_000)
        self.assertEqual(result['av']['drift_change_us'], 0)
        self.assertEqual(result['missing_flash_ids'], [])
        self.assertEqual(result['missing_beep_ids'], [])

    def test_live_join_only_reports_unpaired_ids_inside_valid_observation(self):
        flashes = [(n, float(2*n)) for n in (0, 3, 4, 5, 6, 7, 9)]
        beeps = [(0, 0.), (3, 6.2), (4, 10.1), (5, None), (6, 12.2), (8, 16.2)]
        result = pair_live_cues(flashes, beeps, (0, 17), [(0, 9_000_000), (10_000_000, 20_000_000)])
        self.assertEqual(result['av']['cue_ids'], [3, 6])
        self.assertEqual(result['excluded_cue_ids'], [0, 4, 5, 9])
        self.assertEqual(result['missing_beep_ids'], [7])
        self.assertEqual(result['missing_flash_ids'], [8])

    def test_live_tag_errors_outside_valid_audio_do_not_hide_good_observations(self):
        samples = array('f', [0]) * 20000  # 10,000 stereo frames.
        metrics = live_numbered_metrics([(30, True, .5)], samples, [9000, 9500],
                                        {9000: 1., 9500: 7.}, (0, 8), [(6_000_000, 8_000_000)])
        self.assertEqual(metrics['flash_cues'], [(0, .5)])
        self.assertEqual(len(metrics['cue_errors']), 1)
        self.assertIn('sample 9500', metrics['cue_errors'][0])

    def test_every_cue_between_graded_endpoints_must_be_observed(self):
        cues = [(n, 2 * n) for n in (0, 1, 2, 3, 4, 6, 7, 8)]
        with self.assertRaisesRegex(AssertionError, 'missing or out-of-order cue IDs'):
            numbered_av.pair_cues(cues, cues, (0, 18))

    def test_two_flash_frames_are_one_cue_but_missing_first_is_not_backdated(self):
        self.assertEqual(numbered_av.flash_cues([(149, False, 1.9), (151, True, 2.02),
            (151, True, 2.03), (270, True, 4.03), (271, True, 4.04)]), [(1, 2.02), (2, 4.03)])


if __name__ == '__main__':
    unittest.main()
