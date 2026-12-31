# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import page_outcome_probe as probe


class ReportsTest(unittest.TestCase):
    def test_no_report_may_leave_any_page(self):
        for product in (True, False):
            for mode in probe.MODES:
                self.assertIn('speed', probe.judge_reports({'speed'}, {'rules'}, product, mode))

    def test_the_product_and_stateless_pages_do_not_even_try(self):
        for product, mode in ((True, 'default'), (True, 'stateless'), (False, 'stateless')):
            self.assertIsNone(probe.judge_reports(set(), set(), product, mode))
            self.assertIn('rules', probe.judge_reports(set(), {'rules'}, product, mode))

    def test_a_verification_build_that_refused_nothing_proves_nothing(self):
        self.assertIsNone(probe.judge_reports(set(), {'rules', 'speed'}, False, 'default'))
        for refused in (set(), {'rules'}):
            self.assertIn('nothing is proven', probe.judge_reports(set(), refused, False, 'default'))

    def test_only_reports_count_in_the_log_of_the_guard(self):
        log = ('{"annotation_id": "reporting", "endpoint": "https://localhost:1/report/rules"}\n'
               '{"annotation_id": "other", "endpoint": "https://localhost:1/page"}\n')
        self.assertEqual(probe.refused_reports(log), {'rules'})

    def test_the_page_asks_for_every_kind(self):
        headers = probe.report_headers(8443)
        for kind in probe.KINDS:
            self.assertIn(f'{kind}="https://localhost:8443/report/{kind}"', headers['Reporting-Endpoints'])


class DesktopTest(unittest.TestCase):
    def test_only_calls_about_the_wake_lock_count(self):
        log = 'READY_AUTOLOCK_BUS\nINHIBIT app words\nTRIGGER sleep\nUNINHIBIT 7\n'
        self.assertEqual(probe.inhibitions(log), ['INHIBIT', 'UNINHIBIT'])


class RenderersTest(unittest.TestCase):
    def test_only_renderers_of_this_browser_are_found(self):
        table = {1: (0, b'init'), 10: (1, b'app'), 11: (10, b'app --type=zygote'), 12: (11, b'app --type=renderer'),
                 13: (10, b'app --type=gpu-process'), 20: (1, b'app'), 21: (20, b'app --type=renderer')}
        self.assertEqual(probe.renderers(10, table), [12])


class BuildTest(unittest.TestCase):
    def test_the_arguments_tell_a_product_from_a_verification_build(self):
        with tempfile.TemporaryDirectory() as folder:
            arguments = Path(folder) / 'args.gn'
            arguments.write_text('alloy_enable_diagnostic_logging = true\n')
            self.assertFalse(probe.is_product(Path(folder)))
            arguments.write_text('is_debug = false\n')
            self.assertTrue(probe.is_product(Path(folder)))


if __name__ == '__main__':
    unittest.main()
