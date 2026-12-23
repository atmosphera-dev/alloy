# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later

import json
from pathlib import Path
import sys
import unittest

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'tools'))

from package_sdk_linux import SDK_API_HASH


class PinConsistencyTest(unittest.TestCase):
    def setUp(self):
        self.pins = json.loads((REPO / 'pins.json').read_text())

    def test_required_source_revisions_and_tool_pins(self):
        self.assertLessEqual({'brave-core', 'chromium', 'cef', 'tooling'}, self.pins.keys())
        for key in ('brave-core', 'chromium', 'cef'):
            self.assertRegex(self.pins[key]['revision'], r'\A[a-f0-9]{40}\Z')
        self.assertRegex(self.pins['chromium']['tag'], r'\A[0-9]+(?:\.[0-9]+){3}\Z')
        self.assertEqual(self.pins['chromium']['tag'].split('.')[2], self.pins['cef']['branch'])
        self.assertRegex(self.pins['tooling']['brave_depot_tools'], r'\A[a-f0-9]{40}\Z')
        self.assertRegex(self.pins['tooling']['node'], r'\Av[0-9]+(?:\.[0-9]+){2}\Z')
        self.assertRegex(self.pins['tooling']['pnpm'], r'\A[0-9]+(?:\.[0-9]+){2}\Z')

    def test_readme_matches_chromium_pin_and_sdk_hash(self):
        readme = (REPO / 'README.md').read_text()
        self.assertIn(f'`{self.pins["chromium"]["tag"]}`', readme)
        self.assertIn(f'`{SDK_API_HASH}`', readme)

    def test_experimental_api_matches_sdk_hash(self):
        self.assertRegex(SDK_API_HASH, r'\A[a-f0-9]{40}\Z')
        self.assertIn(f'`{SDK_API_HASH}`', (REPO / 'docs/experimental-api.md').read_text())

    def test_series_baseline_and_patch_paths(self):
        directory = REPO / 'patches'
        composition = json.loads((directory / 'series.json').read_text())
        baseline = composition['cef_baseline']
        self.assertEqual(set(baseline), {'clean', 'offset', 'conflict'})
        for value in baseline.values():
            self.assertIs(type(value), int)
            self.assertGreaterEqual(value, 0)
        self.assertEqual(baseline['conflict'], len(set(composition['cef_resolutions'])))
        self.assertEqual(baseline['conflict'], len(composition['cef_resolutions']))
        self.assertTrue(composition['series'])
        for row in composition['series']:
            with self.subTest(patch=row['patch']):
                path = (directory / row['patch']).resolve()
                self.assertTrue(path.is_relative_to(directory))
                self.assertTrue(path.is_file())
