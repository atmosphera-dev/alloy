#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Exercise the real Player's clock handoff on gm-m4, never the host desktop."""
import argparse
import ctypes
import json
import os
from pathlib import Path
import socket
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import ark_media_test as runner
from guest_test_support.media.devices import AudioService


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--evidence', type=Path, required=True)
    args = parser.parse_args()
    assert socket.gethostname() == 'alloy-gm-m4'
    assert os.environ['TMPDIR'] == '/home/builder/work/tmp'
    work = Path('/home/builder/work/alloy')
    binary, root = args.binary.resolve(), args.evidence.absolute()
    assert binary.is_relative_to(work) and root.is_relative_to(work) and root == root.resolve()
    root.mkdir(parents=True, exist_ok=False)
    assert ctypes.CDLL(None).prctl(36, 1, 0, 0, 0) == 0
    cases = {}
    for mode in ('after-start', 'before-start', 'during-start', 'without-clock'):
        case = root / mode
        case.mkdir()
        private = case / 'private'
        private.mkdir()
        env = runner.environment(private, binary.parent,
                                 dict(audio_server='unix:/unused', sink=dict(name='alloy_app')))
        audio = None
        outcome = dict(passed=False, scope='Real Player PCM startup independent of clock mapping; no video acceptance')
        try:
            audio = AudioService(case / 'audio', env)
            env['PULSE_SERVER'] = audio.server
            with (case / 'run.log').open('wb') as log:
                process = subprocess.run([str(binary), str(case / 'app'), mode], env=env,
                    stdout=log, stderr=subprocess.STDOUT, timeout=20, start_new_session=True)
            outcome['returncode'] = process.returncode
            if process.returncode == 0:
                state = json.loads((case / 'app/result.json').read_text())
                outcome['app'] = state
                outcome['passed'] = state['source_audio_frames'] == state['playback_source_audio_frames'] == \
                    state['audio_frames'] == 64 * 480 and state['timestamp_gap_frames'] == state['audio_gaps'] == 0
        except Exception as error:
            outcome['error'] = str(error)
        finally:
            if audio:
                audio.close()
            outcome['cleanup'] = runner.cleanup_children()
            outcome['passed'] = bool(outcome['passed'] and outcome['cleanup']['passed'])
            cases[mode] = outcome
    result = dict(passed=all(c['passed'] for c in cases.values()), cases=cases)
    runner.save(root / 'result.json', result)
    print('REFERENCE_CLOCK_STARTUP', json.dumps({k:dict(passed=v['passed'], returncode=v.get('returncode'))
                                                for k, v in cases.items()}), flush=True)
    return 0 if result['passed'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
