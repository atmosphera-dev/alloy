# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from array import array
from pathlib import Path
import sys
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from guest_test_support.media.analyze import observed_flashes, pair, pulse_samples


class MediaAnalysisTests(unittest.TestCase):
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


if __name__ == '__main__':
    unittest.main()
