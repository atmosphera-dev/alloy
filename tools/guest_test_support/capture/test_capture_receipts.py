#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Unit tests for capture_receipts.contract_ends_ok."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from capture_receipts import (contract_ends_ok, contract_kind, unbound_receipts,
                              REVOKED, TRACK_STOPPED, UNBOUND, START_FAILED, DEVICE_REMOVED,
                              PAGE_ABORTED, RECONFIGURE,
                              CASE_MODES, case_ends_ok, expected_reasons)


class ContractEndsTest(unittest.TestCase):
    def test_unbind(self):
        self.assertTrue(contract_ends_ok('unbind', [(1,), (2,)], [(1, UNBOUND), (2, TRACK_STOPPED)]))
        self.assertFalse(contract_ends_ok('unbind', [(1,), (2,)], [(1, TRACK_STOPPED), (2, TRACK_STOPPED)]))
        self.assertFalse(contract_ends_ok('unbind', [(1,)], [(1, UNBOUND)]))
        self.assertFalse(contract_ends_ok('unbind', [(1,), (2,)], [(2, TRACK_STOPPED), (1, UNBOUND)]))

    def test_app_end(self):
        self.assertTrue(contract_ends_ok('app-end', [(3,), (4,)], [(3, REVOKED), (4, TRACK_STOPPED)]))
        self.assertFalse(contract_ends_ok('app-end', [(3,), (4,)], [(3, TRACK_STOPPED), (4, TRACK_STOPPED)]))
        self.assertFalse(contract_ends_ok('app-end', [(3,), (4,)], [(3, REVOKED)]))

    def test_revoke(self):
        starts = [(5,), (6,), (7,)]
        self.assertTrue(contract_ends_ok('revoke', starts, [(5, REVOKED), (6, REVOKED), (7, TRACK_STOPPED)]))
        self.assertTrue(contract_ends_ok('revoke', starts, [(6, REVOKED), (5, REVOKED), (7, TRACK_STOPPED)]))
        self.assertFalse(contract_ends_ok('revoke', starts, [(5, REVOKED), (7, TRACK_STOPPED), (6, REVOKED)]))
        self.assertFalse(contract_ends_ok('revoke', starts[:2], [(5, REVOKED), (6, REVOKED)]))
        self.assertFalse(contract_ends_ok('revoke', starts, [(5, REVOKED), (6, TRACK_STOPPED), (7, TRACK_STOPPED)]))

    def test_microphone_modes_follow_the_same_rules(self):
        self.assertTrue(contract_ends_ok('mic-unbind', [(1,), (2,)], [(1, UNBOUND), (2, TRACK_STOPPED)]))
        self.assertFalse(contract_ends_ok('mic-unbind', [(1,)], [(1, UNBOUND)]))
        self.assertTrue(contract_ends_ok('mic-app-end', [(3,), (4,)], [(3, REVOKED), (4, TRACK_STOPPED)]))
        self.assertFalse(contract_ends_ok('mic-app-end', [(3,), (4,)], [(3, TRACK_STOPPED), (4, TRACK_STOPPED)]))
        starts = [(5,), (6,), (7,)]
        self.assertTrue(contract_ends_ok('mic-revoke', starts, [(6, REVOKED), (5, REVOKED), (7, TRACK_STOPPED)]))
        self.assertFalse(contract_ends_ok('mic-revoke', starts, [(5, REVOKED), (6, TRACK_STOPPED), (7, TRACK_STOPPED)]))

    def test_contract_kind(self):
        self.assertEqual(contract_kind('unbind'), 'CAMERA')
        self.assertEqual(contract_kind('revoke'), 'CAMERA')
        self.assertEqual(contract_kind('mic-unbind'), 'MIC')
        self.assertEqual(contract_kind('mic-app-end'), 'MIC')
        with self.assertRaises(ValueError):
            contract_kind('capture')

    def test_unbound_receipts(self):
        # The unbind cases bind again: two OnUnbound receipts.
        self.assertEqual(unbound_receipts('unbind'), 2)
        self.assertEqual(unbound_receipts('mic-unbind'), 2)
        self.assertEqual(unbound_receipts('revoke'), 1)
        self.assertEqual(unbound_receipts('capture'), 1)

    def test_expected_reasons(self):
        self.assertEqual(expected_reasons('start-busy'), {'CAMERA': [START_FAILED], 'MIC': []})
        self.assertEqual(expected_reasons('mic-start-error'), {'MIC': [START_FAILED], 'CAMERA': []})
        self.assertEqual(expected_reasons('mic-started-retry'), {'MIC': [TRACK_STOPPED], 'CAMERA': []})
        self.assertEqual(expected_reasons('writes'), {'CAMERA': [TRACK_STOPPED], 'MIC': []})
        self.assertEqual(expected_reasons('mic-removal'),
                         {'MIC': [DEVICE_REMOVED, TRACK_STOPPED], 'CAMERA': []})
        self.assertIn('mic-writes', CASE_MODES)
        self.assertIn('removal', CASE_MODES)
        self.assertEqual(expected_reasons('mic-mute'), {'MIC': [TRACK_STOPPED], 'CAMERA': []})
        self.assertEqual(expected_reasons('pick-other'), {'CAMERA': [TRACK_STOPPED], 'MIC': []})
        self.assertEqual(expected_reasons('reconfigure'),
                         {'CAMERA': [RECONFIGURE, TRACK_STOPPED], 'MIC': []})
        self.assertEqual(expected_reasons('reconfigure-abort'),
                         {'CAMERA': [RECONFIGURE, PAGE_ABORTED], 'MIC': []})
        self.assertEqual(expected_reasons('combined-exact'),
                         {'MIC': [REVOKED, TRACK_STOPPED], 'CAMERA': [REVOKED, TRACK_STOPPED]})
        self.assertEqual(expected_reasons('combined-start-fail'),
                         {'MIC': [START_FAILED], 'CAMERA': [START_FAILED]})
        for mode in CASE_MODES:
            self.assertEqual(set(expected_reasons(mode)), {'MIC', 'CAMERA'})
        with self.assertRaises(ValueError):
            expected_reasons('unbind')

    def test_case_ends(self):
        self.assertTrue(case_ends_ok([REVOKED, TRACK_STOPPED], [(1,), (3,)], [(1, REVOKED), (3, TRACK_STOPPED)]))
        self.assertFalse(case_ends_ok([REVOKED, TRACK_STOPPED], [(1,), (3,)], [(3, TRACK_STOPPED), (1, REVOKED)]))
        self.assertFalse(case_ends_ok([START_FAILED], [(1,)], [(1, START_FAILED), (1, START_FAILED)]))
        self.assertFalse(case_ends_ok([START_FAILED], [(1,), (2,)], [(1, START_FAILED)]))
        self.assertTrue(case_ends_ok([], [], []))
        self.assertFalse(case_ends_ok([], [(1,)], []))

    def test_unknown_mode(self):
        with self.assertRaises(ValueError):
            contract_ends_ok('capture', [], [])
        with self.assertRaises(ValueError):
            contract_ends_ok('mic-capture', [], [])


if __name__ == '__main__':
    unittest.main()
