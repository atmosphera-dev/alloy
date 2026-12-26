# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import itertools
from pathlib import Path
import sys
from types import SimpleNamespace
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


class WaitTest(unittest.TestCase):
    def app(self, rows):
        app = probe.App.__new__(probe.App)
        app.events = []
        app.arrivals = SimpleNamespace(get=lambda timeout: next(rows))
        return app

    def test_a_wait_finds_its_event_among_others(self):
        rows = iter([dict(event='tick', name='view'), dict(event='done', name='view')])
        self.assertEqual(self.app(rows).wait('done', 'view'), dict(event='done', name='view'))

    def test_a_wait_gives_up_although_other_events_keep_arriving(self):
        with self.assertRaises(probe.Missing):
            self.app(itertools.repeat(dict(event='tick', name='view'))).wait('done', 'view', limit=0.01)


if __name__ == '__main__':
    unittest.main()
