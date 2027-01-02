# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from pathlib import Path
import sys
import unittest
from urllib.error import URLError
from urllib.request import urlopen

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import regular_page_probe as probe


class RegularPageProbe(unittest.TestCase):
    def test_a_server_can_go_away_and_come_back_at_its_address(self):
        server = probe.PageServer(pages={'/gone': (410, 'left')})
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
