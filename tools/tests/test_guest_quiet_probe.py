# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import guest_quiet_probe as quiet  # noqa: E402


def wakes(**roles):
    return {role: {'wakes': count, 'cpu': 0} for role, count in roles.items()}


class QuietProbeTest(unittest.TestCase):
    def test_a_listener_who_left_costs_nothing_more(self):
        before = wakes(app=10, browser=3, audio=115, renderer=100)
        heard = wakes(app=500, browser=300, audio=215, renderer=101)
        self.assertEqual(quiet.still_heard(before, heard, wakes(app=10, browser=1, audio=116, renderer=102)), [])
        self.assertEqual(quiet.still_heard(before, heard, heard), ['app', 'browser', 'audio'])
        self.assertEqual(quiet.still_heard(before, heard, wakes(app=10, browser=1, audio=215, renderer=100)),
                         ['audio'])
        busy = wakes(app=10, browser=1, audio=115, renderer=100)
        busy['browser']['cpu'] = 100  # A loop that never sleeps does not wake.
        self.assertEqual(quiet.still_heard(before, heard, busy), ['browser'])

    def test_only_the_thread_of_the_host_counts(self):
        rows = [dict(role='browser', thread='main', wakes=2, cpu=1), dict(role='browser', thread='Chrome_IOThread',
                wakes=50, cpu=9), dict(role='app', thread='main', wakes=70, cpu=9)]
        self.assertEqual((quiet.host({'threads': rows}), quiet.host({'threads': rows}, 'cpu')), (2, 1))


if __name__ == '__main__':
    unittest.main()
