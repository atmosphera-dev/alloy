#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Compile/exercise direct monitoring on gm-m4's private Pulse, never desktop audio."""
import argparse
import json
import os
from pathlib import Path
import socket
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from guest_test_support.media.devices import AudioService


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
    binary = root / 'probe'
    command = ['g++', '-std=c++20', '-O2', '-Wall', '-Wextra', '-Werror', '-pthread',
        '-I' + str(repo / 'src'), str(repo / 'tools/tests/reference_audio_monitor_probe.cc'),
        '-lpulse', '-lpulse-simple', '-o', str(binary)]
    (root / 'build.json').write_text(json.dumps(command) + '\n')
    subprocess.run(command, check=True)
    home = root / 'home'
    home.mkdir(mode=0o700)
    env = dict(os.environ, HOME=str(home), XDG_RUNTIME_DIR=str(home))
    audio = AudioService(root / 'audio', env)
    try:
        env['PULSE_SERVER'] = audio.server
        return subprocess.run([str(binary), str(root)], env=env, timeout=20).returncode
    finally:
        audio.close()


if __name__ == '__main__':
    raise SystemExit(main())
