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


class SettingsRoutesTest(unittest.TestCase):
    NAME = 'brave/browser/resources/settings/brave_routes.ts'
    BEFORE = "  if (pageVisibility.origin) {\n"
    AFTER = "  }\n  r.SHIELDS = r.BASIC.createSection('/shields',\n    'shields')\n"

    def test_the_whole_statement_goes_on_one_line_or_more(self):
        for statement in ("    r.ORIGIN = r.BASIC.createSection('/origin', 'origin')\n",
                          "    r.ORIGIN = r.BASIC.createSection('/origin', 'origin',\n"
                          "      loadTimeData.getString('braveOriginTitle'), 'product-origin')\n"):
            text = (self.BEFORE + statement + self.AFTER).encode()
            self.assertEqual(self.BEFORE + self.AFTER, prune_origin.render(self.NAME, text).decode())


class HalfStatementTest(unittest.TestCase):
    def test_a_rewrite_that_breaks_the_brackets_is_refused(self):
        name = 'brave/browser/resources/settings/br/settings_main.ts'
        text = "import {\n  A,\n} from '../brave_origin_page/a.js'\n"
        self.assertEqual(text, prune_origin.render('brave/other.ts', text.encode()).decode())
        with self.assertRaisesRegex(RuntimeError, 'half of a statement'):
            prune_origin.render(name, b"import a, { b } from 'x'\nimport { brave_origin_page,\n  c } from 'y'\n")


if __name__ == '__main__':
    unittest.main()
