# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from pathlib import Path
import signal
import subprocess
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import request_loss_probe as probe

URL = 'http://site.test/held'


def complete(status, url=URL, request='1'):
    return dict(event='request-complete', url=url, status=status, request=request)


def loading(value):
    return dict(event='loading', loading=value)


def error(code):
    return dict(event='load-error', url=URL, error=code)


def console(text):
    return dict(event='console', text=text)


class CheckOutcomeTest(unittest.TestCase):
    def check(self, *rows, name='held', kind='page', kill=True):
        started = dict(event='requested', url=URL, request='1')
        return probe.check_outcome(name, kind, kill, [started, *rows], URL)

    def refused(self, *rows, **options):
        with self.assertRaises(AssertionError):
            self.check(*rows, **options)

    def test_a_lost_page_load_is_one_error_for_page_and_app(self):
        self.check(complete(4), error(-2), complete(1, 'http://site.test/plain', '2'))
        self.refused(error(-2))
        self.refused(complete(4))
        self.refused(complete(4), complete(4), error(-2))
        self.refused(complete(4), error(-2), error(-2))
        self.refused(complete(1), error(-2))
        self.refused(complete(4), error(-3))

    def test_a_later_load_of_the_error_page_is_another_request(self):
        first = [loading(True), error(-2), loading(False), complete(4)]
        again = [loading(True), error(-3), complete(4, request='2')]
        self.check(*first, *again)
        self.refused(*first, error(-2), *again)
        self.refused(*first, *again, complete(4))
        self.refused(*first[:-1], *again)

    def test_a_lost_fetch_fails_once(self):
        self.check(complete(4), console('failed TypeError'), kind='fetch')
        self.refused(complete(4), kind='fetch')
        self.refused(complete(4), console(f'fetched {len(probe.BODY)}'), kind='fetch')

    def test_without_a_kill_and_with_the_answer_of_the_app_the_request_succeeds(self):
        self.check(complete(1), kill=False)
        self.check(complete(1), name='own-answer')
        self.check(complete(1), console(f'fetched {len(probe.OWN)}'), name='own-answer', kind='fetch')
        self.refused(complete(4), error(-2), kill=False)
        self.refused(complete(1), console('fetched 7'), name='own-answer', kind='fetch')


class SelectionTest(unittest.TestCase):
    def test_every_case_runs_with_and_without_a_kill_in_the_modes_that_know_it(self):
        rows = probe.selection(['held', 'own-answer-saves-cookies'], probe.MODES)
        self.assertEqual(len(rows), 16 + 8)
        self.assertEqual({row[0] for row in rows if row[1] != 'held'}, set(probe.COOKIE_MODES))

    def test_a_selection_without_a_case_is_an_error_and_no_pass(self):
        self.assertEqual(probe.selection(['own-answer-saves-cookies'], ['default']), [])
        arguments = ['probe', '--out', 'out', '--evidence', 'evidence', '--mode', 'default',
                     '--case', 'own-answer-saves-cookies']
        with patch.object(sys, 'argv', arguments), patch('sys.stderr'), self.assertRaises(SystemExit) as end:
            probe.main()
        self.assertEqual(end.exception.code, 2)


class NetworkProcessTest(unittest.TestCase):
    def test_a_stopped_process_does_not_outlive_its_case(self):
        child = subprocess.Popen(['sleep', '600'])
        self.addCleanup(child.wait)
        self.addCleanup(child.kill)
        with patch.object(probe, 'network_process', lambda _app: child.pid):
            with self.assertRaises(ValueError), probe.NetworkProcess(None) as network:
                network.send(signal.SIGSTOP)
                raise ValueError
        self.assertEqual(child.wait(60), -signal.SIGKILL)


if __name__ == '__main__':
    unittest.main()
