# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from array import array
import unittest

from run_reference_playback_log import check_logging_monitor


class PlaybackLogMonitorTests(unittest.TestCase):
    def check_capture(self, markers, monitor=None):
        samples = array('f', [0, 0])
        for value in markers:
            samples.extend((.25, .25 + value / 65536) if value is not None else (0, 0))
        active = [i for i in range(len(samples) // 2) if samples[2 * i] != 0]
        if monitor is None:
            monitor = [{'first_sample': 0, 'frames': len(samples) // 2}]
        return check_logging_monitor(samples, active, monitor, submitted_frames=12, fragment_bytes=16)

    def test_accepts_at_most_one_fragment_at_each_capture_boundary(self):
        result = self.check_capture(range(2, 10))
        self.assertTrue(result['passed'])
        self.assertEqual((result['omitted_start_frames'], result['omitted_end_frames']), (2, 2))
        self.assertFalse(self.check_capture(range(3, 12))['passed'])
        self.assertFalse(self.check_capture(range(9))['passed'])

    def test_rejects_silent_missing_or_repeated_interior_frame(self):
        for wrong in (None, 4, 6):
            with self.subTest(wrong=wrong):
                self.assertFalse(self.check_capture((2, 3, 4, wrong, 6, 7, 8, 9))['passed'])

    def test_rejects_reported_native_monitor_hole(self):
        self.assertFalse(self.check_capture(range(12), [
            {'first_sample': 0, 'frames': 7},
            {'first_sample': 7, 'frames': 0, 'missing_frames': 1},
            {'first_sample': 7, 'frames': 6},
        ])['passed'])
