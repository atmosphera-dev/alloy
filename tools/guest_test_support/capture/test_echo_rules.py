# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import unittest

import echo_rules as r


def page(ec, **levels):
    return {'rate': 48000, 'ec': ec, 'echoCancellation': ec, **levels}


OFF = page(False, seg1_far=-26.0, injected_far=-26.1, seg2_near=-23.0,
           seg3_far=-26.0, seg3_near=-23.0, after_far=-26.0)


class DelayRules(unittest.TestCase):
    def test_passes_with_erle_near_and_controls(self):
        on = page(True, seg1_far=-50.0, seg2_near=-23.5, seg3_far=-40.0, seg3_near=-25.0)
        control = page(True, seg1_far=-26.5)
        ok, detail = r.judge_delay(OFF, on, control, 'silence')
        self.assertTrue(ok, detail)
        self.assertEqual(24.0, detail['values']['erle_db'])
        self.assertEqual(14.0, detail['values']['double_talk']['erle_db'])

    def test_erle_under_15_db_fails(self):
        on = page(True, seg1_far=-40.9, seg2_near=-23.0)
        ok, detail = r.judge_delay(OFF, on, page(True, seg1_far=-26.0), 'silence')
        self.assertFalse(ok)
        self.assertFalse(detail['rules']['erle'])

    def test_near_end_lost_fails(self):
        on = page(True, seg1_far=-50.0, seg2_near=-26.1)
        ok, detail = r.judge_delay(OFF, on, page(True, seg1_far=-26.0), 'silence')
        self.assertFalse(detail['rules']['near'])
        self.assertFalse(ok)

    def test_a_control_passes_until_it_shows_the_reduction(self):
        on = page(True, seg1_far=-50.0, seg2_near=-23.0)
        self.assertTrue(r.judge_delay(OFF, on, page(True, seg1_far=-31.5), 'silence')[0])
        self.assertFalse(r.judge_delay(OFF, on, page(True, seg1_far=-41.0), 'silence')[0])

    def test_a_control_that_reduces_fails(self):
        on = page(True, seg1_far=-50.0, seg2_near=-23.0)
        ok, detail = r.judge_delay(OFF, on, page(True, seg1_far=-45.0), 'no_reference')
        self.assertFalse(detail['rules']['control_no_reference'])
        self.assertFalse(ok)

    def test_mismeasured_baseline_or_missing_processing_fails(self):
        on = page(True, seg1_far=-50.0, seg2_near=-23.0)
        off = dict(OFF, seg1_far=-32.0)
        self.assertFalse(r.judge_delay(off, on, page(True, seg1_far=-32.0), 's')[0])
        unprocessed = dict(on, echoCancellation=False)
        self.assertFalse(r.judge_delay(OFF, unprocessed, page(True, seg1_far=-26.0), 's')[0])
        self.assertFalse(r.judge_delay(OFF, {'error': 'x'}, page(True, seg1_far=-26.0), 's')[0])


class EventRules(unittest.TestCase):
    def test_reset_needs_erle_after(self):
        self.assertTrue(r.judge_reset(OFF, page(True, seg1_far=-50.0, after_far=-45.0))[0])
        self.assertFalse(r.judge_reset(OFF, page(True, seg1_far=-50.0, after_far=-30.0))[0])
        self.assertFalse(r.judge_reset(OFF, page(True, seg1_far=-50.0))[0])

    def test_null_returns_the_echo_in_guest_views(self):
        on = page(True, seg1_far=-50.0, after_far=-26.5)
        self.assertTrue(r.judge_null(OFF, on, guest=True)[0])
        kept = page(True, seg1_far=-50.0, after_far=-48.0)
        self.assertFalse(r.judge_null(OFF, kept, guest=True)[0])
        self.assertTrue(r.judge_null(OFF, kept, guest=False)[0])


class Receipts(unittest.TestCase):
    LOG = ['ALLOY_ECHO_T0', 'ALLOY_ECHO_EVENT unbind', 'ALLOY_ECHO_END 7 6',
           'ALLOY_ECHO_UNBOUND 6',
           'ALLOY_ECHO_WRITES mic_missed 0 ref_before 500 0 0 0 ref_after 0 600 0 0']

    def test_writes_parse(self):
        self.assertEqual({'mic_missed': 0,
                          'ref_before': {'accepted': 500, 'full': 0, 'invalid': 0, 'ended': 0},
                          'ref_after': {'accepted': 0, 'full': 600, 'invalid': 0, 'ended': 0}},
                         r.writes(self.LOG))
        self.assertIsNone(r.writes(['ALLOY_ECHO_WRITES mic_missed 0']))
        self.assertIsNone(r.writes(self.LOG + self.LOG[-1:]))

    def test_one_ending_then_one_unbound(self):
        self.assertTrue(r.judge_ending(self.LOG, r.UNBOUND)[0])
        self.assertFalse(r.judge_ending(self.LOG, r.VIEW_CLOSED)[0])
        twice = self.LOG + ['ALLOY_ECHO_END 7 6']
        self.assertFalse(r.judge_ending(twice, r.UNBOUND)[0])
        reversed_order = ['ALLOY_ECHO_UNBOUND 6', 'ALLOY_ECHO_END 7 6']
        self.assertFalse(r.judge_ending(reversed_order, r.UNBOUND)[0])
        faulted = self.LOG + ['ALLOY_CAPTURE_FIXTURE_FAULT echo start']
        self.assertFalse(r.judge_ending(faulted, r.UNBOUND)[0])


class ReferenceLifetime(unittest.TestCase):
    # The app's own trace: ring sizes, reference ring unmaps, and the times
    # of its detach, unbind, close-view and reference packet sends.
    RINGS = [61832, 123656]
    PACKETS = [1.0, 2.0, 3.0]

    def judge(self, event, **over):
        sends = dict(rings=self.RINGS, unmaps=[5.0], detaches=[], unbinds=[],
                     close_views=[], packets=self.PACKETS)
        sends.update(over)
        return r.judge_reference_lifetime(event, **sends)

    def test_each_event_ends_at_its_own_message(self):
        self.assertTrue(self.judge('null', detaches=[4.0])[0])
        self.assertTrue(self.judge('unbind', unbinds=[4.0])[0])
        # The view's ring may be unmapped before a queued packet goes out;
        # the binding ends at the close-view message after it on the wire.
        ok, detail = self.judge('close', unmaps=[2.5], close_views=[4.0])
        self.assertTrue(ok, detail)

    def test_a_packet_after_the_end_fails(self):
        ok, detail = self.judge('close', close_views=[2.5])
        self.assertFalse(ok)
        self.assertEqual([3.0], detail['late_packets'])
        self.assertFalse(self.judge('null', detaches=[2.5])[0])
        self.assertFalse(self.judge('unbind', unbinds=[2.5])[0])

    def test_a_missing_end_or_no_packets_fails(self):
        self.assertFalse(self.judge('close')[0])
        self.assertFalse(self.judge('unbind', unbinds=[4.0], packets=[])[0])

    def test_detach_only_for_null(self):
        self.assertFalse(self.judge('null', detaches=[4.0, 4.1])[0])
        self.assertFalse(self.judge('null')[0])
        self.assertFalse(self.judge('unbind', unbinds=[4.0], detaches=[3.5])[0])

    def test_one_reference_ring_unmapped_once(self):
        self.assertFalse(self.judge('unbind', unbinds=[4.0], rings=[61832])[0])
        self.assertFalse(self.judge('unbind', unbinds=[4.0], unmaps=[])[0])
        self.assertFalse(self.judge('unbind', unbinds=[4.0], unmaps=[5.0, 6.0])[0])


if __name__ == '__main__':
    unittest.main()
