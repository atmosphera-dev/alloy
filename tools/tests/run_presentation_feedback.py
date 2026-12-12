#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Exercise optional SDK timing and virtual-output fallback, never physical latency."""
import argparse
import ctypes
import os
from pathlib import Path
import socket
import sys

from run_feedback_off_comparison import run_case
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import ark_media_test as runner
from guest_test_support.media.generate import generate


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--runtime', type=Path, required=True)
    parser.add_argument('--evidence', type=Path, required=True)
    args = parser.parse_args()
    assert socket.gethostname() == 'alloy-gm-m4'
    assert os.environ['TMPDIR'] == '/home/builder/work/tmp'
    work = Path('/home/builder/work/alloy')
    runtime, root = args.runtime.resolve(), args.evidence.absolute()
    assert runtime.is_relative_to(work) and root.is_relative_to(work) and root == root.resolve()
    assert ctypes.CDLL(None).prctl(36, 1, 0, 0, 0) == 0
    source = generate(work / 'support/m4/feedback-off-fixture', 150)
    result = run_case(runtime, root, source, 100, native_timing=True)
    # Headless Weston supplies unsupported/variable output feedback. The app
    # must explicitly clear it, not invent a phase or change source timestamps.
    result['checks']['copied_timing_exercised'] = result['timing_samples'] > 0
    result['checks']['unsupported_output_cleared'] = result['timing_clears'] == result['timing_samples']
    result['checks']['no_invented_phase'] = result['native_receipts'] == result['phased_receipts'] == 0
    result['passed'] = bool(result['passed'] and all(result['checks'].values()))
    runner.save(root / 'result.json', result)
    print('PRESENTATION_FEEDBACK_CPU_FALLBACK', result['passed'],
          'samples', result['timing_samples'], 'native-receipts', result['native_receipts'], flush=True)
    return 0 if result['passed'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
