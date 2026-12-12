# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import ark_media_test as runner


class ClickDiagnosticTests(unittest.TestCase):
    def test_schedule_fits_100_nonoverlapping_probes_in_short(self):
        delays = [runner.probe_interval(i) for i in range(1, 100)]
        self.assertGreaterEqual(min(delays), .413)
        self.assertLessEqual(max(delays), .509)
        self.assertLess(5 + sum(delays) + 1, 60)
        self.assertGreater(len(set(delays)), 90)

    def test_mode_is_short_not_full_acceptance(self):
        with tempfile.TemporaryDirectory() as directory:
            state = Path(directory) / 'state'
            root = Path(directory) / 'bundle'
            tracker = mock.Mock(owned={}); tracker.finish.return_value = dict(passed=True, leftovers=[])
            result = dict(passed=True, status='PASS', checks={}, scratch_cleanup=dict(passed=True))
            with mock.patch.dict(os.environ, {'XDG_STATE_HOME': str(state)}), \
                 mock.patch.object(runner, 'wayland_session', return_value={}), \
                 mock.patch.object(runner, 'verify_bundle', return_value={}), \
                 mock.patch.object(runner, 'preflight', return_value=dict(sink=dict(name='test'))), \
                 mock.patch.object(runner, 'ScratchTracker', return_value=tracker), \
                 mock.patch.object(runner, 'run_stage', return_value=result) as stage, \
                 mock.patch.object(runner.ctypes, 'CDLL') as libc:
                libc.return_value.prctl.return_value = 0
                self.assertEqual(runner.main(['--bundle', str(root), '--input-probes', '100']), 0)
            self.assertEqual(stage.call_count, 1)
            self.assertEqual(stage.call_args.args[2:4], ('short', 60))
            self.assertEqual(stage.call_args.kwargs['input_probes'], 100)
            summary = json.loads(next((state / 'alloy-guest-test/results').glob('*/summary.json')).read_text())
            self.assertEqual(summary['mode'], 'input-diagnostic')
            self.assertFalse(summary['full_acceptance'])


if __name__ == '__main__':
    unittest.main()
