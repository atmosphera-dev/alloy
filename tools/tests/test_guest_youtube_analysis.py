# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from pathlib import Path
import sys
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from guest_test_support.media.youtube import stats


class YouTubeAnalysisTests(unittest.TestCase):
    def test_source_mode_is_current_not_optimal(self):
        value = stats('Current / Optimal Res 854x480@30 / 1920x1080@60\n0 dropped of 1200')
        self.assertEqual(value['selected_mode'], (854, 480, 30))
        self.assertEqual(value['source_total'], 1200)
        self.assertNotEqual(value['selected_mode'], (1920, 1080, 60))


if __name__ == '__main__':
    unittest.main()
