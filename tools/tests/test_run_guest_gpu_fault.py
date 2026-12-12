# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from contextlib import redirect_stdout
import io
from pathlib import Path
import subprocess
import sys
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from run_guest_gpu_fault import TEST, verify_allocator_fault


class GuestGpuFaultTest(unittest.TestCase):
    def test_zero_exit_without_named_pass_is_not_proof(self):
        for state in ('SKIPPED', 'OK'):
            with self.subTest(state=state), redirect_stdout(io.StringIO()), \
                 mock.patch('run_guest_gpu_fault.subprocess.run') as run:
                run.return_value = subprocess.CompletedProcess([], 0, f'[ {state} ] {TEST} (1 ms)\n')
                if state == 'SKIPPED':
                    with self.assertRaisesRegex(AssertionError, 'did not run'):
                        verify_allocator_fault('binary', '/dev/dri/renderD128')
                else:
                    verify_allocator_fault('binary', '/dev/dri/renderD128')
                self.assertEqual(run.call_args.kwargs['env']['ALLOY_TEST_RENDER_NODE'], '/dev/dri/renderD128')
