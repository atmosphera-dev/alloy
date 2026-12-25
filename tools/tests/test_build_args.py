# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""V8 runs GN on a copy of args.gn in another directory under out/."""
from pathlib import Path
import re
import unittest

ARGS = Path(__file__).resolve().parents[1] / 'args'


class BuildArgsTest(unittest.TestCase):
    def test_imports_resolve_from_any_directory_under_out(self):
        for path in ARGS.iterdir():
            for name in re.findall(r'^import\("([^"]+)"\)', path.read_text(), re.M):
                with self.subTest(file=path.name, name=name):
                    if name.startswith('//'):
                        continue
                    self.assertTrue(name.startswith('../alloy_args/'))
                    self.assertTrue((ARGS / Path(name).name).is_file())


if __name__ == '__main__':
    unittest.main()
