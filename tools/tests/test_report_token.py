# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Only the page of the run can report its events."""
from functools import partial
import http.client
import http.server
import json
from pathlib import Path
import re
import sys
import tempfile
import threading
import time
import unittest

TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))
import guest_input_probe as input_probe
import guest_integration_probe as integration_probe
from guest_test_support.report_token import ReportToken


class Serving(unittest.TestCase):
    def serve(self, handler):
        server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), handler)
        self.addCleanup(server.server_close)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.shutdown)
        return server

    def request(self, server, method, path, body=None):
        connection = http.client.HTTPConnection('127.0.0.1', server.server_port, timeout=20)
        self.addCleanup(connection.close)
        connection.request(method, path, body)
        reply = connection.getresponse()
        return reply.status, reply.read()


class InputReports(Serving):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        page = self.root / 'page.html'
        page.write_text('<input id="letters">')
        self.fixture = input_probe.Fixture(page, self.root)
        self.server = self.serve(partial(input_probe.Handler, self.fixture))
        self.row = json.dumps(dict(path='/us', seq=1, type='ready'))

    def test_the_address_in_the_page_is_accepted(self):
        status, page = self.request(self.server, 'GET', '/us')
        self.assertEqual(status, 200)
        address = re.search(rb"sendBeacon\('([^']+)'", page)[1].decode()
        self.assertEqual(self.request(self.server, 'POST', address, self.row)[0], 204)
        self.assertEqual(self.fixture.events('/us'), [json.loads(self.row)])
        self.fixture.reports.check()

    def test_a_report_without_the_token_of_this_run_is_no_event_and_fails_the_case(self):
        for number, address in enumerate(('/event', '/event?report=', '/event?report=' + ReportToken().value,
                                          '/event?report=%C3%A9', '/event?other=' + self.fixture.reports.value), 1):
            with self.subTest(address=address):
                self.assertEqual(self.request(self.server, 'POST', address, self.row)[0], 403)
                self.assertEqual(self.fixture.events('/us'), [])
                with self.assertRaisesRegex(AssertionError, f'^{number} report'):
                    self.fixture.reports.check()


class LateReports(unittest.TestCase):
    def test_a_report_that_is_refused_while_the_server_ends_fails_the_case(self):
        reports, entered = ReportToken(), threading.Event()

        class Late(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_POST(self):
                entered.set()
                give_up = time.monotonic() + 20
                while self.server.socket.fileno() != -1 and time.monotonic() < give_up:
                    time.sleep(.01)
                reports.admit(self, '')

        with self.assertRaisesRegex(AssertionError, '^1 report'):
            with reports.serving(Late) as server:
                connection = http.client.HTTPConnection('127.0.0.1', server.server_port, timeout=30)
                self.addCleanup(connection.close)
                connection.request('POST', '/result', b'')
                self.assertTrue(entered.wait(20))
                reports.check()  # Nothing yet.

    def test_a_failure_in_the_case_is_not_hidden(self):
        reports = ReportToken()
        with self.assertRaisesRegex(RuntimeError, 'the case failed'):
            with reports.serving(http.server.BaseHTTPRequestHandler):
                reports.refused = 1
                raise RuntimeError('the case failed')


class CloseRaceReports(Serving):
    def test_an_effect_counts_only_with_the_token_of_this_race(self):
        server = self.serve(integration_probe.Fixture)
        server.close_race_token = ReportToken()
        server.close_race_native, server.close_race_effect = threading.Event(), None
        self.assertEqual(self.request(server, 'POST', '/close-race/edit-1/edit', b'')[0], 403)
        self.assertFalse(server.close_race_native.is_set())
        self.assertIsNone(server.close_race_effect)
        with self.assertRaises(AssertionError):
            server.close_race_token.check()
        path = f'/close-race/{server.close_race_token.value}/edit'
        self.assertEqual(self.request(server, 'POST', path, b'x')[0], 204)
        self.assertEqual(server.close_race_effect, (path, b'x'))


class Pages(unittest.TestCase):
    def test_every_page_with_a_deciding_report_takes_a_token(self):
        for name in ('media/input_observer.js', 'enumerate_probe.html'):
            with self.subTest(page=name):
                reports = ReportToken()
                body = (TOOLS / 'guest_test_support' / name).read_bytes()
                page = reports.page(body)
                self.assertNotIn(ReportToken.PLACEHOLDER, page)
                self.assertIn(reports.value.encode(), page)
        with self.assertRaises(AssertionError):
            ReportToken().page(b'<title>none</title>')
        self.assertNotEqual(ReportToken().value, ReportToken().value)


if __name__ == '__main__':
    unittest.main()
