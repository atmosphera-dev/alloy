# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import os
from pathlib import Path
import ssl
import sys
import tempfile
import unittest
from urllib.request import urlopen

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import guest_certificate_handler_probe as probe


class FakeClient:
    def __init__(self, events):
        self.events = events


class GuestCertificateHandlerProbe(unittest.TestCase):
    def test_a_server_can_change_its_certificate(self):
        with tempfile.TemporaryDirectory(dir=os.environ.get('TMPDIR')) as directory, \
                probe.fixture(Path(directory) / 'servers') as servers:
            server = servers.https('127.0.0.1')
            address = server.server_address[:2]

            def shown():
                return ssl.PEM_cert_to_DER_cert(ssl.get_server_certificate(address))
            self.assertEqual(shown(), servers.der)
            server.tls, other = servers.issue('other')
            self.assertNotEqual(other, servers.der)
            self.assertEqual(shown(), other)
            with urlopen(servers.page, timeout=10) as response:
                self.assertIn(b'<title>READY</title>', response.read())

    def test_only_later_questions_count(self):
        app = object.__new__(probe.Driver)
        app.client = FakeClient([dict(event='certificate', id=1), dict(event='queued'),
                                 dict(event='certificate', id=2), dict(event='load')])
        self.assertEqual([row['id'] for row in app.questions(1)], [2])
        self.assertEqual([row['event'] for row in app.callbacks(1)], ['certificate', 'load'])


if __name__ == '__main__':
    unittest.main()
