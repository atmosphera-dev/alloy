# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from pathlib import Path
import subprocess
import tempfile
import unittest


class PresentationTimingTests(unittest.TestCase):
    def test_native_clock_model_and_bounded_mailbox(self):
        repo=Path(__file__).resolve().parents[2]
        with tempfile.TemporaryDirectory() as directory:
            binary=Path(directory)/'presentation-timing'
            subprocess.run(['g++','-std=c++20','-O2','-Wall','-Wextra','-Werror',
                '-I'+str(repo/'src'),str(repo/'tools/testdata/presentation-timing.cc'),'-o',str(binary)],check=True,timeout=60)
            result=subprocess.run([str(binary)],check=True,capture_output=True,text=True,timeout=10)
            self.assertIn('NoFeedbackLeavesNativeCadenceUntouched PASS',result.stdout)
            self.assertIn('PRESENTATION_TIMING_MODEL_AND_MAILBOX_PASS',result.stdout)
