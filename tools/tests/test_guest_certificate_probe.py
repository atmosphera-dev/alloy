# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import os
from pathlib import Path
import shutil
import ssl
import subprocess
import sys
import tempfile
import unittest
from urllib.request import urlopen

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import guest_certificate_probe as probe


class FakeChannel:
    """Answers evaluate() from a list and accepts the stop."""
    number = 1

    def __init__(self, answers):
        self.answers = list(answers)

    def evaluate(self, _expression, **_options):
        return self.answers.pop(0)

    def closed(self):
        pass


class FakeGuest:
    """Completes navigations with the given statuses, and connects like a browser."""

    def __init__(self, server, statuses, ways, leaks=False):
        self.server, self.statuses, self.ways, self.leaks = server, list(statuses), ways, leaks
        self.client = self

    def command(self, op, **_fields):
        if op == 'navigate':
            self.server.connections.append('127.0.0.1')
        return 0

    def wait(self, _name, _event, _predicate, after=0):
        if self.leaks:
            self.server.requests.append('/page')
        return dict(status=self.statuses.pop(0))

    def attach(self, _view):
        return FakeChannel([self.ways, 'text', True])


class FakeServer:
    def __init__(self):
        self.connections, self.requests = [], []


class GuestCertificateProbe(unittest.TestCase):
    def visit(self, statuses, ways=(), leaks=False):
        server = FakeServer()
        guest = FakeGuest(server, statuses, list(ways), leaks)
        return probe.refused_page(guest, 1, 'https://127.0.0.1:1/page', server, 'http://127.0.0.1:2')

    def test_a_refusal_that_stays_passes(self):
        self.assertEqual(self.visit([-202, 200, -202])['again'], -202)

    def test_every_way_around_fails_the_probe(self):
        for arguments in (dict(statuses=[200, 200, 200]),
                          dict(statuses=[-202, 200, -202], ways=['#proceed-link']),
                          dict(statuses=[-202, 200, 200]),
                          dict(statuses=[-202, 200, -202], leaks=True)):
            with self.subTest(arguments), self.assertRaises(AssertionError):
                self.visit(**arguments)

    def test_servers_count_refused_handshakes_and_real_requests(self):
        with tempfile.TemporaryDirectory(dir=os.environ.get('TMPDIR')) as directory, \
                probe.servers(Path(directory)) as opened:
            bad = opened['first']
            url = f'https://127.0.0.1:{bad.server_port}/data'
            with self.assertRaises(OSError):
                urlopen(url, timeout=10)
            self.assertEqual((len(bad.connections), bad.requests), (1, []))
            trusting = ssl.create_default_context(cafile=str(Path(directory) / 'certificate.pem'))
            with urlopen(url, timeout=10, context=trusting) as response:
                self.assertEqual(response.read(), b'body')
            self.assertEqual((len(bad.connections), bad.requests), (2, ['/data']))

    @unittest.skipUnless(shutil.which('certutil'), 'needs certutil')
    def test_a_stored_certificate_is_noticed(self):
        with tempfile.TemporaryDirectory(dir=os.environ.get('TMPDIR')) as directory:
            probe.certificate(Path(directory))
            database = 'sql:' + directory
            subprocess.run(['certutil', '-N', '--empty-password', '-d', database], check=True)
            self.assertEqual(probe.stored_objects(Path(directory) / 'cert9.db'), 0)
            subprocess.run(['certutil', '-A', '-d', database, '-n', 'fixture', '-t', 'C,,',
                            '-i', str(Path(directory) / 'certificate.pem')], check=True)
            self.assertGreater(probe.stored_objects(Path(directory) / 'cert9.db'), 0)


if __name__ == '__main__':
    unittest.main()
