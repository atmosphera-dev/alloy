#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Compile and exercise the native presentation phase on the assigned cloud guest."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import socket
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--evidence', type=Path, required=True)
    args = parser.parse_args()
    assert socket.gethostname() == 'alloy-gm-m4'
    assert os.environ['TMPDIR'] == '/home/builder/work/tmp'
    root = args.evidence.resolve()
    assert root.is_relative_to('/home/builder/work/alloy')
    root.mkdir(parents=True, exist_ok=False)
    repo = Path(__file__).resolve().parents[2]
    source = repo / 'tools/testdata/reference-presentation-clock.cc'
    header = repo / 'src/brave/alloy/guest/media/reference_timeline.h'
    binary = root / 'probe'
    command = ['g++', '-std=c++20', '-O2', '-Wall', '-Wextra', '-Werror',
               '-I' + str(repo / 'src'), str(source), '-o', str(binary)]
    subprocess.run(command, check=True)
    result = subprocess.run([str(binary)], check=True, capture_output=True, text=True)
    print(result.stdout, end='')
    (root / 'result.json').write_text(json.dumps(dict(passed=True, commands=[command, [str(binary)]],
        source_sha256=hashlib.sha256(source.read_bytes()).hexdigest(),
        header_sha256=hashlib.sha256(header.read_bytes()).hexdigest(), output=result.stdout), indent=2) + '\n')


if __name__ == '__main__':
    main()
