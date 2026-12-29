# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""The unit tests of the probe pages' own scripts, which need Node."""
from pathlib import Path
import subprocess
import unittest

TOOLS = Path(__file__).resolve().parents[1]


class PageScriptTests(unittest.TestCase):
    def test_every_script_test_passes(self):
        scripts = sorted(TOOLS.rglob('*_test.mjs'))
        self.assertTrue(scripts)
        for script in scripts:
            with self.subTest(script=script.relative_to(TOOLS)):
                result = subprocess.run(['node', '--test', str(script)],
                                        capture_output=True, text=True, timeout=60)
                self.assertEqual(0, result.returncode, result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main()
