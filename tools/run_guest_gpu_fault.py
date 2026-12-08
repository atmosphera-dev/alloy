#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Run the mandatory post-open GPU allocator fault on a real render node."""
import argparse
import os
from pathlib import Path
import re
import subprocess

TEST = 'GuestGpuNativeFault.AllocatorReceivesExactOpenRenderDeviceBeforeFailure'


def verify_allocator_fault(binary, node):
    result = subprocess.run([binary, f'--gtest_filter={TEST}', '--test-launcher-jobs=1',
                             '--test-launcher-retry-limit=0', '--test-launcher-print-test-stdio=always'],
                            env=dict(os.environ, ALLOY_TEST_RENDER_NODE=str(node)),
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, timeout=90)
    print(result.stdout, end='')
    result.check_returncode()
    assert re.search(r'^\[ +OK +\] ' + re.escape(TEST) + r' \(\d+ ms\)$', result.stdout, re.M), (
        'Required real-node post-open allocator fault did not run')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary', type=Path, help='Built alloy_guest_gpu_lease_unittests')
    parser.add_argument('--render-node', type=Path, required=True)
    args = parser.parse_args()
    verify_allocator_fault(args.binary.resolve(), args.render_node)


if __name__ == '__main__':
    main()
