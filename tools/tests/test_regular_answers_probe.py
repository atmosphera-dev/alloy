# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import regular_answers_probe as probe


class RegularAnswersProbe(unittest.TestCase):
    def test_every_answer_has_to_be_as_expected(self):
        seen = dict(beside=dict(picture='SecurityError', script='ran'))
        self.assertEqual(probe.check(seen, beside=dict(picture='SecurityError', script='ran')), seen)
        for expected in (dict(beside=dict(picture='readable', script='ran')),
                         dict(beside=dict(picture='SecurityError')),
                         dict(beside=dict(picture='SecurityError', script='ran', style='readable')),
                         dict(seen, header={})):
            with self.assertRaises((AssertionError, KeyError)):
                probe.check(seen, **expected)

    def test_a_closed_answer_shows_and_runs_but_is_not_read(self):
        self.assertEqual(probe.CLOSED.keys(), set(probe.PLAIN_KINDS))
        self.assertEqual(probe.OWN.keys(), probe.CORS.keys())
        self.assertNotIn('readable', probe.CLOSED.values())


if __name__ == '__main__':
    unittest.main()
