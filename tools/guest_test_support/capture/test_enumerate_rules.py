#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Unit tests for enumerate_rules.py."""
import copy
import unittest

import enumerate_rules as rules


def dev(label, tag, full=False):
    pad = '0' * (32 if full else 16)
    return {'kind': 'audioinput', 'deviceId': f'h-{tag}-{pad}', 'label': label, 'groupId': f'g-{tag}-{pad}'}


def blank(kind='audioinput'):
    return [{'kind': kind, 'deviceId': '', 'label': '', 'groupId': ''}]


class EnumerateRulesTest(unittest.TestCase):
    def test_unbound(self):
        ok, _ = rules.judge_unbound({'ok': True, 'snap': {'audio': [], 'video': []}, 'eventCount': 0})
        self.assertTrue(ok)
        ok, _ = rules.judge_unbound({'ok': True, 'snap': {'audio': blank(), 'video': []}, 'eventCount': 0})
        self.assertFalse(ok)

    def test_ungranted_rejects_spurious_event_or_label_leak(self):
        good = {
            'ok': True,
            'before': {'audio': blank('audioinput'), 'video': blank('videoinput')},
            'cleared': {'audio': [], 'video': blank('videoinput')},
            'eventsAfterClear': 0,
            'restored': {'audio': blank('audioinput'), 'video': blank('videoinput')},
            'eventCount': 0,
        }
        self.assertTrue(rules.judge_ungranted(good)[0])

        spurious = copy.deepcopy(good)
        spurious['eventCount'] = 1
        self.assertFalse(rules.judge_ungranted(spurious)[0])

        leaked = copy.deepcopy(good)
        leaked['before']['audio'] = [dev('Alloy Mic One', 'm1', full=True)]
        self.assertFalse(rules.judge_ungranted(leaked)[0])

    def test_granted_checks_salting_events_and_id_stability(self):
        m1 = dev('Alloy Mic One', 'm1', full=True)
        m2 = dev('Alloy Mic Two', 'm2', full=True)
        m2r = dev('Alloy Mic Two Renamed', 'm2')
        m3 = dev('Alloy Mic Three', 'm3')
        c1 = dev('Alloy Cam One', 'c1', full=True)
        c2 = dev('Alloy Cam Two', 'c2', full=True)
        c2r = dev('Alloy Cam Two Renamed', 'c2')
        c3 = dev('Alloy Cam Three', 'c3')
        m2s = dev('Alloy Mic Two', 'm2')
        c2s = dev('Alloy Cam Two', 'c2')
        good = {
            'ok': True,
            'beforeGrant': {'audio': blank('audioinput'), 'video': blank('videoinput')},
            'defaultLabels': {'audio': 'Alloy Mic One', 'video': 'Alloy Cam One'},
            'afterGrant': {'audio': [m1, m2], 'video': [c1, c2]},
            'exactLabels': {'audio': 'Alloy Mic One', 'video': 'Alloy Cam One'},
            'mic2FullIdStable': True,
            'cam2FullIdStable': True,
            'afterAddMic': {'audio': [m1, m3, m2s], 'video': [c2s, c1]},
            'eventsAfterAddMic': 1,
            'afterRenameMic': {'audio': [m1, m2r, m3], 'video': [c1, c2s]},
            'eventsAfterRenameMic': 2,
            'afterRemoveMic': {'audio': [m1, m2r], 'video': [c1, c2s]},
            'eventsAfterRemoveMic': 3,
            'afterAddCam': {'audio': [m1, m2r], 'video': [c1, c3, c2s]},
            'eventsAfterAddCam': 4,
            'afterRenameCam': {'audio': [m1, m2r], 'video': [c1, c2r, c3]},
            'eventsAfterRenameCam': 5,
            'afterRemoveCam': {'audio': [m1, m2r], 'video': [c1, c2r]},
            'eventsAfterRemoveCam': 6,
            'afterNoop': {'audio': [m1, m2r], 'video': [c1, c2r]},
            'eventsAfterNoop': 6,
            'eventCount': 6,
        }
        self.assertTrue(rules.judge_granted(good)[0])

        raw_leak = copy.deepcopy(good)
        raw_leak['afterGrant']['audio'][0]['deviceId'] = 'enum-mic-1'
        self.assertFalse(rules.judge_granted(raw_leak)[0])

        extra_event = copy.deepcopy(good)
        extra_event['eventsAfterAddMic'] = 2
        self.assertFalse(rules.judge_granted(extra_event)[0])

        noop_event = copy.deepcopy(good)
        noop_event['eventCount'] = 7
        self.assertFalse(rules.judge_granted(noop_event)[0])

        for kind in ('audio', 'video'):
            with self.subTest(noop=kind):
                replaced = copy.deepcopy(good)
                original = replaced['afterNoop'][kind][1]
                replaced['afterNoop'][kind][1] = {**original, 'deviceId': original['deviceId'] + '-new'}
                self.assertFalse(rules.judge_granted(replaced)[0])

                reordered = copy.deepcopy(good)
                reordered['afterNoop'][kind].reverse()
                self.assertTrue(rules.judge_granted(reordered)[0])

        id_changed = copy.deepcopy(good)
        id_changed['mic2FullIdStable'] = False
        self.assertFalse(rules.judge_granted(id_changed)[0])

    def test_revoke_and_nav(self):
        m1 = dev('Alloy Mic One', 'm1')
        m2 = dev('Alloy Mic Two', 'm2')
        c1 = dev('Alloy Cam One', 'c1')
        c2 = dev('Alloy Cam Two', 'c2')
        good = {
            'ok': True,
            'pre': {
                'beforeGrant': {'audio': blank('audioinput'), 'video': blank('videoinput')},
                'whileGranted': {'audio': [m1, m2], 'video': [c2, c1]},
                'afterRevoke': {'audio': blank('audioinput'), 'video': blank('videoinput')},
                'eventsBeforePostRevokeMutate': 0,
                'clearedAfterRevoke': {'audio': [], 'video': blank('videoinput')},
                'eventsAfterRevokeMutate': 0,
            },
            'afterNav': {'audio': blank('audioinput'), 'video': blank('videoinput')},
            'clearedAfterNav': {'audio': [], 'video': blank('videoinput')},
            'eventsAfterNav': 0,
        }
        self.assertTrue(rules.judge_revoke(good)[0])

        leaked_after = copy.deepcopy(good)
        leaked_after['pre']['eventsAfterRevokeMutate'] = 1
        self.assertFalse(rules.judge_revoke(leaked_after)[0])

        for field in ('clearedAfterRevoke', 'clearedAfterNav'):
            for video in ([], [c1], blank('videoinput') * 2, blank('audioinput')):
                with self.subTest(field=field, video=video):
                    changed = copy.deepcopy(good)
                    snapshot = changed['pre'] if field == 'clearedAfterRevoke' else changed
                    snapshot[field]['video'] = video
                    self.assertFalse(rules.judge_revoke(changed)[0])


if __name__ == '__main__':
    unittest.main()
