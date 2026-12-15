# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import copy
import sys
import unittest
from array import array
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from guest_test_support.recording.verify_overlay import verify_gaps, verify_timeline


class OverlayTimelineTest(unittest.TestCase):
    def setUp(self):
        self.origin = 100_000
        self.attempts = [
            dict(id=1, capture_us=115_000, view=1, document=2, generation=3,
                 surface=0, kind='pointer', outcome='accepted', point=[40, 50],
                 limit_us=130_000, effect=[1, 40, 50, 1]),
            dict(id=2, capture_us=145_000, view=1, document=2, generation=3,
                 surface=1, kind='pointer', outcome='rejected:popup-surface',
                 point=[40, 50], limit_us=170_000, effect=None),
        ]
        self.events = [
            dict(id=1, capture_us=115_000, time_us=15_000, view=1,
                 document=2, generation=3, surface=0, kind='pointer',
                 outcome='accepted', details=dict(x=40, y=50)),
            dict(id=2, capture_us=145_000, time_us=45_000, view=1,
                 document=2, generation=3, surface=1, kind='pointer',
                 outcome='rejected:popup-surface', details=dict(x=40, y=50)),
        ]
        self.pictures = [(10_000, (0, 0, 0, 0)),
                         (20_000, (1, 40, 50, 1)),
                         (40_000, (1, 40, 50, 1)),
                         (60_000, (1, 40, 50, 1)),
                         (80_000, (1, 40, 50, 1))]

    def verify(self, events):
        return verify_timeline(events, self.attempts, self.pictures, self.origin)

    def test_complete_timeline(self):
        self.assertEqual(self.verify(self.events), 2)

    def test_dropped_rejection_is_red(self):
        with self.assertRaisesRegex(ValueError, 'event IDs'):
            self.verify(self.events[:1])

    def test_timestamp_moved_off_picture_is_red(self):
        changed = copy.deepcopy(self.events)
        changed[0]['time_us'] = 40_000
        with self.assertRaisesRegex(ValueError, 'capture clock'):
            self.verify(changed)

    def test_wrong_outcome_is_red(self):
        changed = copy.deepcopy(self.events)
        changed[1]['outcome'] = 'accepted'
        with self.assertRaisesRegex(ValueError, 'outcome'):
            self.verify(changed)

    def test_wrong_surface_or_coordinates_is_red(self):
        for field, value in [('surface', 1), ('details', {'x': 41, 'y': 50})]:
            with self.subTest(field=field), self.assertRaises(ValueError):
                changed = copy.deepcopy(self.events)
                changed[0][field] = value
                self.verify(changed)

    def test_page_did_not_use_accepted_action(self):
        self.pictures[1] = (20_000, (0, 0, 0, 0))
        with self.assertRaisesRegex(ValueError, 'decoded page effect'):
            self.verify(self.events)


class OverlayGapTest(unittest.TestCase):
    def setUp(self):
        self.gap = dict(sequence=2, reference_us=11_000, frames=480, time_us=10_000,
                        reason='injected-app-omission')
        self.recorder = dict(audio_base_us=1000, audio_admission_base_us=100_000,
                             timestamp_gap_frames=480, audio_frames=1440, audio_gaps=0, video_gaps=0)
        self.pcm = array('f', [0.1] * 960 + [0] * 960 + [0.1] * 960)

    def test_decoded_gap_is_exactly_the_reported_omission(self):
        self.assertEqual(verify_gaps([self.gap], self.pcm, self.recorder, 100_000, 1), 480)

    def test_unreported_gap_is_red(self):
        with self.assertRaisesRegex(ValueError, 'Missing injected PCM gap'):
            verify_gaps([], self.pcm, self.recorder, 100_000, 1)

    def test_reported_gap_with_non_silent_pcm_is_red(self):
        self.pcm[1000] = 0.1
        with self.assertRaisesRegex(ValueError, 'does not decode to silence'):
            verify_gaps([self.gap], self.pcm, self.recorder, 100_000, 1)
