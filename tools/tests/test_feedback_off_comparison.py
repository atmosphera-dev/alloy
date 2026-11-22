# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import unittest

from run_feedback_off_comparison import compare


class FeedbackOffComparisonTests(unittest.TestCase):
    @staticmethod
    def cases(*values):
        return [dict(commit=dict(p95_us=value)) for value in values]

    def test_observed_control_noise_is_not_a_fixed_allowance(self):
        baseline = self.cases(500000, 510000, 505000)
        result = compare(baseline, self.cases(506000, 509000, 508000))
        self.assertTrue(result['passed'])
        self.assertEqual(result['observed_control_noise_us'], 10000)
        self.assertEqual(result['median_delta_us'], 3000)

    def test_the_reported_ark_sized_regression_is_not_hidden(self):
        baseline = self.cases(500000, 505000, 501000)
        result = compare(baseline, self.cases(528000, 533000, 529000))
        self.assertFalse(result['passed'])
        self.assertEqual(result['median_delta_us'], 28000)

    def test_repeatable_controls_admit_no_arbitrary_slack(self):
        self.assertFalse(compare(self.cases(1000, 1000), self.cases(1001, 1001))['passed'])
        self.assertTrue(compare(self.cases(1000, 1000), self.cases(1000, 1000))['passed'])
