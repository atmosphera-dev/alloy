# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import itertools
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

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


class StartTest(unittest.TestCase):
    def test_an_app_that_never_gets_ready_is_ended(self):
        started = []
        with tempfile.TemporaryDirectory() as folder:
            binary = Path(folder) / 'app'
            binary.write_text('#!/bin/sh\nexec sleep 600\n')
            binary.chmod(0o700)

            def never(app, *_args):
                started.append(app)
                raise probe.Missing('ready')
            with patch.object(probe.App, 'wait', never), self.assertRaises(probe.Missing):
                probe.App(binary, folder, Path(folder))
        self.assertIsNotNone(started[0].process.returncode)
        self.assertTrue(started[0].errors.closed)


if __name__ == '__main__':
    unittest.main()
