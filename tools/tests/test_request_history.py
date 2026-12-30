# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""A probe's server writes its request history once, when it closes."""
import json
from pathlib import Path
import socket
import sys
import tempfile
import threading
import unittest
from unittest import mock
from urllib.request import urlopen

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import profile_probe
import worker_probe


class RequestHistory(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))

    def history(self, module, make_server, name, path):
        """What the file holds after ten requests and a failure of the probe."""
        with mock.patch.object(module, 'save', wraps=module.save) as save:
            server = make_server()
            threading.Thread(target=server.serve_forever, daemon=True).start()
            with self.assertRaisesRegex(RuntimeError, 'the probe failed'):
                try:
                    for number in range(10):
                        urlopen(f'http://127.0.0.1:{server.server_port}{path}{number}', timeout=20).read()
                    self.assertEqual(save.call_count, 0)
                    raise RuntimeError('the probe failed')
                finally:
                    server.shutdown()
                    server.server_close()
            self.assertEqual(save.call_count, 1)
        return json.loads((self.root / name).read_text())

    def late(self, module, server, name, path):
        """The history when a request is recorded only after the file was written, or a second later."""
        entered, saved = threading.Event(), threading.Event()
        original, write = server.RequestHandlerClass, module.save

        class Late(original):
            def do_GET(self):
                entered.set()
                saved.wait(1)
                super().do_GET()

        def save(*args):
            write(*args)
            saved.set()

        server.RequestHandlerClass = Late
        threading.Thread(target=server.serve_forever, daemon=True).start()
        with mock.patch.object(module, 'save', save):
            client = socket.create_connection(('127.0.0.1', server.server_port), timeout=20)
            self.addCleanup(client.close)
            client.sendall(f'GET {path} HTTP/1.1\r\nHost: x\r\n\r\n'.encode())
            self.assertTrue(entered.wait(20))
            server.shutdown()
            server.server_close()
        self.assertIn(b' 200 ', client.recv(100))
        return json.loads((self.root / name).read_text()), server

    def test_a_request_that_is_under_way_is_in_the_history(self):
        with self.subTest(probe='profile'):
            fixture = profile_probe.Fixture(None, None, self.root, secure=False)
            rows, server = self.late(profile_probe, fixture, 'server.json', '/page/a')
            self.assertEqual([row['path'] for row in rows], ['/page/a'])
            # The connection was kept for another request. That does not hold the end up.
            self.assertEqual(server.handling, {})
        with self.subTest(probe='worker'):
            rows, server = self.late(worker_probe, worker_probe.Server(self.root), 'requests.json', '/page')
            self.assertEqual(rows, ['/page'])
            self.assertEqual(server.handling, {})

    def test_profile_probe(self):
        rows = self.history(profile_probe, lambda: profile_probe.Fixture(None, None, self.root, secure=False),
                            'server.json', '/page/')
        self.assertEqual([row['path'] for row in rows], [f'/page/{number}' for number in range(10)])

    def test_worker_probe(self):
        rows = self.history(worker_probe, lambda: worker_probe.Server(self.root), 'requests.json', '/nested.js?')
        self.assertEqual(rows, [f'/nested.js?{number}' for number in range(10)])


if __name__ == '__main__':
    unittest.main()
