# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from pathlib import Path
import struct
import sys
import unittest
from urllib.request import urlopen
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import guest_devtools_probe as probe


def png(width, height, rows=None):
    def chunk(kind, body):
        return struct.pack('>I', len(body)) + kind + body + struct.pack('>I', zlib.crc32(kind + body))
    pixels = (b'\0' + bytes(3 * width)) * (height if rows is None else rows)
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(pixels)) + chunk(b'IEND', b''))


class GuestDevToolsProbe(unittest.TestCase):
    def test_png_needs_every_row_and_intact_chunks(self):
        self.assertEqual(probe.png_size(png(4, 3)), (4, 3))
        with self.assertRaises(AssertionError):
            probe.png_size(png(4, 3, rows=2))
        damaged = bytearray(png(4, 3))
        damaged[-6] ^= 1
        with self.assertRaises(AssertionError):
            probe.png_size(bytes(damaged))

    def test_a_refusal_needs_the_gate_code_and_a_reason(self):
        self.assertEqual(probe.error_of(dict(error=dict(code=-32601, message='why')), 'M'), 'why')
        for reply in (dict(result={}), dict(error=dict(code=-32000, message='why')),
                      dict(error=dict(code=-32601, message=''))):
            with self.assertRaises(AssertionError):
                probe.error_of(reply, 'M')

    def test_a_channel_closes_once_and_last(self):
        def rows(*kinds):
            return [dict(event=kind, channel=1) for kind in kinds] + [dict(event='cdp', channel=2)]
        self.assertEqual(probe.channel_history(rows('cdp', 'cdp-unavailable', 'cdp-closed'), 1),
                         ['cdp', 'cdp-unavailable', 'cdp-closed'])
        for kinds in (('cdp',), ('cdp-closed', 'cdp-closed'), ('cdp-closed', 'cdp')):
            with self.assertRaises(AssertionError):
                probe.channel_history(rows(*kinds), 1)

    def test_every_listed_method_is_sent_once_and_in_a_working_order(self):
        methods = probe.listed_methods()
        order = probe.sending_order(methods)
        self.assertEqual(sorted(order), sorted(methods))
        place = {method: index for index, method in enumerate(order)}
        for earlier, later in (('DOM.enable', 'CSS.enable'), ('CSS.enable', 'CSS.addRule'),
                               ('CSS.addRule', 'DOM.getDocument'), ('DOM.getDocument', 'Page.navigate'),
                               ('Page.navigate', 'Page.reload'), ('Page.stopLoading', 'DOM.disable')):
            self.assertLess(place[earlier], place[later])

    def test_only_words_about_trust_count_as_such_a_refusal(self):
        for message in ('Runtime.getHeapUsage is not allowed for untrusted clients',
                        'Locale override is only available to trusted clients'):
            self.assertEqual(probe.trust_refusal(dict(error=dict(code=-32000, message=message))), message)
        for reply in (dict(result={}), dict(error=dict(message='No dialog is showing')),
                      dict(error=dict(message='untrustedclients'))):
            self.assertIsNone(probe.trust_refusal(reply))

    def test_fixture_serves_pages_and_named_bodies(self):
        with probe.fixture_server() as (port, requests):
            base = f'http://127.0.0.1:{port}'
            with urlopen(base + '/page?second') as page:
                self.assertIn(b'<title>READY</title>', page.read())
            with urlopen(base + '/data') as data:
                self.assertEqual(data.read(), b'body of /data')
        self.assertEqual(requests, [('127.0.0.1', '/page'), ('127.0.0.1', '/data')])


if __name__ == '__main__':
    unittest.main()
