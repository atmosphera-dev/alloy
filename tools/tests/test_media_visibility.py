# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Separate missed refreshes from hidden-window cadence, in the build guest."""
from pathlib import Path
import sys
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from guest_test_support.media import visibility


def events(count=240, period=16667):
    result = [dict(event='presentation-clock', app_us=1, compatible=True),
              dict(event='output-mode', app_us=2, output=1, width=1920, height=1080,
                   refresh_millihz=round(1e9 / period))]
    for index in range(count):
        at = 1000000 + index * period
        result.extend([dict(event='surface-commit', app_us=at, commit=index),
            dict(event='frame-callback', app_us=at + period, commit=index),
            dict(event='presentation-feedback', app_us=at + period + 100, commit=index,
                 submitted_app_us=at, presented_app_us=at + period, refresh_ns=period * 1000,
                 output=1, sequence=index + 1, flags=7, mapping_uncertainty_us=1)])
    result.append(dict(event='window-end', app_us=result[-1]['app_us'] + 1000))
    return sorted(result, key=lambda e: e['app_us'])


class VisibilityCadenceTests(unittest.TestCase):
    def test_one_or_two_missed_vblanks_remain_valid_and_are_counted(self):
        for missing in ((40,), (40, 41)):
            sample = [e for e in events() if e['event'] != 'frame-callback' or e['commit'] not in missing]
            check = visibility.inspect(sample)
            self.assertTrue(check['valid'], check['invalid_intervals'])
            self.assertEqual(check['missed_frames']['estimated_callback_refreshes_missed'], len(missing))
            self.assertEqual(check['missed_frames']['callback_gap_intervals'], 1)

    def test_presentation_jitter_and_discards_remain_measured_not_invalid(self):
        sample = events()
        for e in sample:
            if e['event'] == 'presentation-feedback' and e['commit'] in (40, 41):
                e['event'] = 'presentation-discarded'
        check = visibility.inspect(sample)
        self.assertTrue(check['valid'], check['invalid_intervals'])
        self.assertEqual(check['missed_frames']['presentation_refreshes_missed'], 2)
        self.assertEqual(check['presentation_feedback']['discarded'], 2)

    def test_stop_longer_than_250ms_is_invalid_even_after_recovery(self):
        sample = [e for e in events() if e['event'] != 'frame-callback' or not 40 <= e['commit'] < 55]
        check = visibility.inspect(sample)
        self.assertFalse(check['valid'])
        self.assertTrue(any('250 ms' in i['reason'] for i in check['invalid_intervals']))

    def test_feedback_stop_longer_than_250ms_is_also_invalid(self):
        sample = [e for e in events() if e['event'] != 'presentation-feedback' or not 40 <= e['commit'] < 55]
        self.assertFalse(visibility.inspect(sample)['valid'])

    def test_late_receipt_cannot_hide_a_fifteen_second_presentation_gap(self):
        sample = [e for e in events(count=960) if e['event'] != 'presentation-feedback'
                  or not 21 <= e['commit'] < 920]
        first, second = [e for e in sample if e['event'] == 'presentation-feedback'
                         and e['commit'] in (20, 920)]
        first['app_us'] = second['app_us'] - 33000
        check = visibility.inspect(sample)
        self.assertEqual(check['status'], 'INVALID')
        self.assertEqual(check['feedback_timing']['max_us'], 15000300)
        self.assertEqual(check['missed_frames']['long_feedback_gaps'], 1)
        self.assertEqual(check['missed_frames']['presentation_refreshes_missed'], 0)
        self.assertIn((first['presented_app_us'], second['presented_app_us']),
                      [(i['start_app_us'], i['end_app_us']) for i in check['invalid_intervals']])

    def test_reordered_receipts_do_not_create_physical_gaps_or_missed_refreshes(self):
        sample = events()
        feedback = [e for e in sample if e['event'] == 'presentation-feedback']
        feedback[10]['app_us'] = feedback[50]['app_us'] - 1
        receipt_order = sorted(feedback, key=lambda e: e['app_us'])
        gaps = list(visibility.presentation_gaps(receipt_order, 1_000_000))
        self.assertTrue(all(right - left == 16667 and skipped == 0 for left, right, skipped in gaps))
        self.assertTrue(visibility.inspect(sample)['valid'])

    def test_sustained_half_rate_is_invalid_without_any_long_gap(self):
        sample = [e for e in events() if e['event'] != 'frame-callback' or e['commit'] % 2 == 0]
        check = visibility.inspect(sample)
        self.assertFalse(check['valid'])
        self.assertLess(check['callback_timing']['max_us'], 250000)
        self.assertTrue(any('sustained' in i['reason'] for i in check['invalid_intervals']))

    def test_short_burst_below_refresh_is_not_sustained_throttling(self):
        sample = [e for e in events() if e['event'] != 'frame-callback' or
                  not (40 <= e['commit'] < 64 and e['commit'] % 2)]
        check = visibility.inspect(sample)
        self.assertTrue(check['valid'], check['invalid_intervals'])
        self.assertEqual(check['missed_frames']['estimated_callback_refreshes_missed'], 12)

    def test_niri_one_second_hidden_callbacks_are_invalid(self):
        sample = [e for e in events(count=360) if e['event'] != 'frame-callback' or
                  not 40 <= e['commit'] < 280 or e['commit'] % 60 == 0]
        check = visibility.inspect(sample)
        self.assertFalse(check['valid'])
        self.assertGreater(check['callback_timing']['max_us'], 900000)

    def test_output_refresh_change_does_not_inherit_a_false_rate_window(self):
        cadence = visibility.CallbackCadence()
        for i in range(180):
            self.assertIsNone(cadence.observe(i * 16667, 16667))
        for i in range(240):
            self.assertIsNone(cadence.observe(3000000 + i * 8333, 8333))

    def test_thirty_minutes_with_occasional_missed_vblanks_stays_valid(self):
        sample = [e for e in events(count=108000) if e['event'] != 'frame-callback' or e['commit'] % 600]
        check = visibility.inspect(sample)
        self.assertTrue(check['valid'], check['invalid_intervals'])
        self.assertGreater(check['missed_frames']['estimated_callback_refreshes_missed'], 100)

    def test_live_warning_also_observes_sustained_throttling(self):
        messages = []
        live = visibility.LiveWarning(messages.append)
        for e in events():
            if e['event'] == 'frame-callback' and e['commit'] % 2:
                continue
            live.observe(e)
            live.check(e['app_us'])
        self.assertEqual(len(messages), 1)
        self.assertIn('Window hidden: keep it visible', messages[0])


if __name__ == '__main__':
    unittest.main()
