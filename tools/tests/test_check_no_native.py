# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


CHECKER = (Path(__file__).resolve().parents[1] / 'guest_test_support'
           / 'capture' / 'check_no_native.py')


class CheckNoNativeTest(unittest.TestCase):
    def check_open(self, path, flags='O_RDONLY|O_CLOEXEC'):
        with tempfile.TemporaryDirectory() as tmp:
            evidence = Path(tmp)
            case = evidence / 'cases' / 'enumerate'
            case.mkdir(parents=True)
            (case / 'trace-complete.json').write_text('{"ok":true}')
            (case / 'syscalls.1').write_text(
                'execve("/probe", ["/probe", "--type=zygote"], []) = 0\n'
                f'openat(AT_FDCWD, "{path}", {flags}) = 3<{path}>\n')
            result = subprocess.run(
                [sys.executable, CHECKER, evidence, '--enumeration', case.name],
                capture_output=True, text=True)
            summary = json.loads((evidence / 'no-native.json').read_text())
            self.assertEqual(summary[case.name]['sound_rows'], 1)
            return result.returncode, summary[case.name]['sound_violations']

    def test_home_directory_name_is_not_an_audio_provider_for_pulse_config(self):
        for user in ('jack', 'pipewire'):
            with self.subTest(user=user):
                self.assertEqual(
                    self.check_open(f'/home/{user}/.config/pulse/client.conf'),
                    (0, []))

    def test_pulse_library_in_jack_provider_directory_is_rejected(self):
        status, violations = self.check_open('/lib/jack/libpulse.so.0')
        self.assertEqual(status, 1)
        self.assertEqual(len(violations), 1)

    def test_writable_pulse_config_in_home_is_still_rejected(self):
        status, violations = self.check_open(
            '/home/jack/.config/pulse/client.conf', 'O_RDWR|O_CLOEXEC')
        self.assertEqual(status, 1)
        self.assertEqual(len(violations), 1)
