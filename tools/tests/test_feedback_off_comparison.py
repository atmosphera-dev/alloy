# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import unittest

from run_feedback_off_comparison import compare


class FeedbackOffComparisonTests(unittest.TestCase):
    @staticmethod
    def cases(*values):
        return [dict(passed=True, commit=dict(p95_us=value),
                     endpoints=dict(raw_presentation=dict(p95_us=value + 100))) for value in values]

    def test_observed_control_noise_is_not_a_fixed_allowance(self):
        baseline = self.cases(500000, 510000, 505000)
        result = compare(baseline, self.cases(506000, 509000, 508000))
        self.assertTrue(result['passed'])
        self.assertEqual(result['observed_control_noise_us'], 10000)
        self.assertEqual(result['median_delta_us'], 3000)

    def test_larger_delta_is_reported_but_does_not_gate(self):
        baseline = self.cases(500000, 505000, 501000)
        result = compare(baseline, self.cases(528000, 533000, 529000))
        self.assertTrue(result['passed'])
        self.assertEqual(result['median_delta_us'], 28000)
        self.assertEqual(result['candidate_presented_p95_us'], [528100, 533100, 529100])

    def test_failed_case_fails_comparison_even_if_faster(self):
        candidate = self.cases(1000, 1000)
        candidate[1]['passed'] = False
        self.assertFalse(compare(self.cases(2000, 2000), candidate)['passed'])
