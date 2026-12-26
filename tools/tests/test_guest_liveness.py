# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""When a guest process may and may not outlive its supervisor's socket."""
from pathlib import Path
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
ENDED = '125'


class GuestLiveness(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(directory.cleanup)
        cls.probe = Path(directory.name) / 'alloy_liveness_probe'
        subprocess.run(['cc', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', '-pthread',
                        '-I', str(REPO / 'src'),
                        str(REPO / 'tools/testdata/guest-lifetime/liveness.c'),
                        str(REPO / 'src/base/process/alloy_guest_runtime.c'),
                        '-o', str(cls.probe)], check=True)

    def outcome(self, *arguments):
        return subprocess.run([self.probe, *arguments], check=True, text=True, timeout=300,
                              stdout=subprocess.PIPE).stdout.strip()

    def test_a_late_event_for_the_acknowledgement_does_not_end_the_process(self):
        self.assertEqual(self.outcome('late-event'), '0')

    def test_a_late_event_does_not_interrupt_a_blocking_read(self):
        self.assertEqual(self.outcome('restart'), '0')

    def test_a_late_event_during_the_engine_exec_does_not_end_the_process(self):
        self.assertEqual(self.outcome('exec'), '0')

    def test_end_of_file_and_later_traffic_end_the_process(self):
        for case in ('end', 'traffic'):
            with self.subTest(case):
                self.assertEqual(self.outcome(case), ENDED)

    def test_a_late_event_does_not_hide_end_of_file_or_later_traffic(self):
        for case in ('late-event-with-end', 'late-event-with-traffic', 'exec-with-end'):
            with self.subTest(case):
                self.assertEqual(self.outcome(case), ENDED)

    def test_real_handshakes_all_succeed(self):
        self.assertEqual(self.outcome('handshakes', '3000'), '0 of 3000')


if __name__ == '__main__':
    unittest.main()
