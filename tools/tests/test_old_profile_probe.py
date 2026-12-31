# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import old_profile_probe as probe


class LostTest(unittest.TestCase):
    def test_everything_that_is_gone_or_changed_is_named(self):
        for mode in probe.MODES:
            self.assertEqual(probe.lost(probe.FILLED, mode), {})
            self.assertEqual(probe.lost({**probe.FILLED, 'blob': False, 'cookie': ''}, mode), {'blob': False, 'cookie': ''})
        self.assertEqual(set(probe.lost({}, 'disk')), set(probe.FILLED))

    def test_only_an_encrypted_profile_may_forget_what_it_holds_in_memory(self):
        found = {**probe.FILLED, 'cached': None, 'file': False, 'worker': 'server words'}
        self.assertEqual(probe.lost(found, 'encrypted'), {})
        self.assertEqual(set(probe.lost(found, 'disk')), {'cached', 'file', 'worker'})

    def test_the_page_reads_what_is_expected(self):
        for name in probe.FILLED:
            self.assertIn(f'{name}: ', probe.SCRIPT)


if __name__ == '__main__':
    unittest.main()
