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


class DisplayAccessTest(unittest.TestCase):
    def test_a_display_without_an_authority_is_enough(self):
        self.assertEqual(probe.display_access(dict(DISPLAY=':7', HOME='/home')), dict(DISPLAY=':7'))
        both = dict(DISPLAY=':7', XAUTHORITY='/authority')
        self.assertEqual(probe.display_access(dict(both, HOME='/home')), both)


class SentUntilItStopsTest(unittest.TestCase):
    def run_with(self, amounts, given_up=False, code=None, limit=60):
        """Each second the server has sent the next amount. The clock moves with it."""
        clock = [0.0]
        held = SimpleNamespace(sent=0, given_up=SimpleNamespace(is_set=lambda: given_up))
        amounts = iter(amounts)

        def sleep(seconds):
            clock[0] += seconds
            held.sent = next(amounts)
        app = SimpleNamespace(process=SimpleNamespace(poll=lambda: code))
        with patch.object(probe.time, 'sleep', sleep), patch.object(probe.time, 'monotonic', lambda: clock[0]), \
                patch.object(probe, 'WAIT', limit):
            return probe.sent_until_it_stops(held, app)

    def test_it_waits_for_the_first_bytes_and_until_no_more_go(self):
        self.assertEqual(self.run_with([0, 0, 5, 9, 9]), 9)

    def test_a_lost_connection_or_app_ends_the_wait(self):
        with self.assertRaisesRegex(AssertionError, 'connection ended'):
            self.run_with(itertools.repeat(0), given_up=True)
        with self.assertRaisesRegex(AssertionError, 'connection ended'):
            self.run_with([5, 5], given_up=True)
        with self.assertRaisesRegex(AssertionError, 'app ended'):
            self.run_with(itertools.repeat(0), code=0)

    def test_it_gives_up_at_the_limit(self):
        with self.assertRaisesRegex(AssertionError, 'still sending after 3 seconds: 0'):
            self.run_with(itertools.repeat(0), limit=3)
        with self.assertRaisesRegex(AssertionError, 'still sending after 3 seconds: 3'):
            self.run_with(itertools.count(1), limit=3)


class EarlyReportsTest(unittest.TestCase):
    def reports(self, **update):
        row = dict(dict(event='update', name='view', received=0, path=''), **update)
        arrivals = iter([row, dict(event='console', name='other', text='alive 42')])
        app = probe.App.__new__(probe.App)
        app.events = []
        app.arrivals = SimpleNamespace(get=lambda timeout: next(arrivals))
        app.send = lambda *_args, **_fields: None
        return probe.early_reports(app, 'other')

    def test_a_report_that_nobody_has_waited_for_counts(self):
        self.assertEqual([row['received'] for row in self.reports(received=65536)], [65536])
        self.assertEqual([row['path'] for row in self.reports(path='/early')], ['/early'])

    def test_an_empty_report_is_fine(self):
        self.assertEqual(self.reports(), [])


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
