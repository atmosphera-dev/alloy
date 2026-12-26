# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import regular_download_probe as probe


class RecordIsGoneTest(unittest.TestCase):
    def listing(self, *domains, ok=True, cancelled=False):
        return dict(ok=ok, cancelled=cancelled, domains=list(domains))

    def test_only_a_complete_listing_without_the_site_counts(self):
        self.assertTrue(probe.record_is_gone(self.listing('other.test'), 'site.test'))
        self.assertFalse(probe.record_is_gone(self.listing('site.test'), 'site.test'))

    def test_a_cancelled_listing_is_no_answer_and_other_failures_are_errors(self):
        self.assertFalse(probe.record_is_gone(self.listing(ok=False, cancelled=True), 'site.test'))
        with self.assertRaises(AssertionError):
            probe.record_is_gone(self.listing(ok=False), 'site.test')


if __name__ == '__main__':
    unittest.main()
