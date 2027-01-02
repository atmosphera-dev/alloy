# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from pathlib import Path
import sys
import unittest
from urllib.error import URLError
from urllib.request import urlopen

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import regular_page_probe as probe

SITE, OTHER = 'one.localhost', 'two.localhost'


def preferences(**tokens):
    return dict(profile=dict(content_settings=dict(exceptions=dict(braveShieldsMetadata={
        f'http://[*.]{host}.localhost,*': dict(setting=setting) for host, setting in tokens.items()}))))


class RegularPageProbe(unittest.TestCase):
    def test_a_token_belongs_to_the_site_that_has_it(self):
        kept = preferences(one=dict(farbling_token='A'), two=dict(other=1))
        self.assertEqual(probe.token_of(kept, SITE), 'A')
        self.assertIsNone(probe.token_of(kept, OTHER))
        self.assertIsNone(probe.token_of({}, SITE))

    def test_every_preference_that_names_a_site_is_found(self):
        kept = dict(a=dict(b={f'http://{SITE},*': 1}), c=['x', f'seen {SITE}'], d=dict(e=OTHER))
        self.assertEqual(probe.names(kept, SITE), [f'a.b.http://{SITE},*', 'c.1'])
        self.assertEqual(probe.names(preferences(two={}), SITE), [])

    def test_a_server_can_go_away_and_come_back_at_its_address(self):
        server = probe.PageServer(pages={'/gone': (410, 'left', 'a=b')})
        try:
            server.start()
            address = f'http://127.0.0.1:{server.port}/'
            with urlopen(address) as answer:
                self.assertEqual(answer.read().decode(), probe.PLAIN)
            server.stop()
            with self.assertRaises(URLError):
                urlopen(address)
            server.start()
            with urlopen(address) as answer:
                self.assertEqual(answer.status, 200)
            self.assertEqual(server.asked, ['/', '/'])
        finally:
            server.stop()

    def test_every_case_names_modes_that_exist(self):
        for name, (check, modes) in probe.CASES.items():
            self.assertTrue(callable(check) and modes and set(modes) <= set(probe.regular.MODES), name)


if __name__ == '__main__':
    unittest.main()
