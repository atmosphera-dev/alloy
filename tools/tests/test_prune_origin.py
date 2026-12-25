# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import prune_origin


class SettingsSourcesTest(unittest.TestCase):
    NAME = 'brave/browser/resources/settings/sources.gni'

    def render(self, text):
        return prune_origin.render(self.NAME, text.encode()).decode()

    def test_one_line_list_keeps_its_name(self):
        text = ('css_files = [ "brave_origin_page/brave_origin_page.css" ]\n'
                'css_files += [ "other.css" ]\n')
        self.assertEqual('css_files = []\ncss_files += [ "other.css" ]\n',
                         self.render(text))

    def test_entries_of_longer_lists_are_removed(self):
        text = ('ts_files = [\n  "a.ts",\n  "brave_origin_page/brave_origin_page.ts",\n'
                '  "b.ts",\n]\n')
        self.assertEqual('ts_files = [\n  "a.ts",\n  "b.ts",\n]\n', self.render(text))


if __name__ == '__main__':
    unittest.main()
