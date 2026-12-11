#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Exercise the actual reference consumer's record command on gm-m4."""
import argparse
from contextlib import closing
import ctypes
import json
import os
from pathlib import Path
import socket
import select
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import ark_media_test as runner
from guest_test_support.media.devices import AudioService


def check_rejection(events, requested_path):
    expected = 'audio delay is no longer supported; live A/V is graded on actual presentation and playback'
    return dict(explicit_error=any(event['event'] == 'invalid-command' and event.get('reason') == expected
                                  for event in events),
                rejected=not requested_path.exists() and
                not any(event['event'] == 'recording' and event['ok'] for event in events))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--runtime', type=Path, required=True)
    parser.add_argument('--evidence', type=Path, required=True)
    args = parser.parse_args()
    assert socket.gethostname() == 'alloy-gm-m4' and os.environ['TMPDIR'] == '/home/builder/work/tmp'
    work = Path('/home/builder/work/alloy')
    runtime, root = args.runtime.resolve(), args.evidence.resolve()
    assert runtime.is_relative_to(work) and root.is_relative_to(work)
    root.mkdir(parents=True, exist_ok=False)
    assert ctypes.CDLL(None).prctl(36, 1, 0, 0, 0) == 0
    results = {}
    for name, operand in [('nonzero', ' 20000'), ('omitted', ''), ('zero', ' 0')]:
        case = root / name
        private = case / 'private'
        private.mkdir(parents=True)
        env = runner.environment(private, runtime, dict(audio_server='unix:/unused', sink=dict(name='alloy_app')))
        result = dict(passed=False)
        with (case / 'output.log').open('xb') as log, closing(AudioService(case / 'audio', env)) as audio:
            env['PULSE_SERVER'] = audio.server
            with subprocess.Popen([str(runtime / 'alloy_guest_media_consumer'), '--developmental-unavailable'],
                                  cwd=case, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, bufsize=0) as consumer:
                while select.select([consumer.stdout], [], [], 20)[0]:
                    line = consumer.stdout.readline()
                    if not line:
                        break
                    log.write(line)
                    if line.startswith(b'GUEST_MEDIA_EVENT {"event":"start-queued"'):
                        consumer.stdin.write(('record app' + operand + '\n').encode())
                        consumer.stdin.flush()
                        break
                output, _ = consumer.communicate(b'close\n', timeout=20)
                log.write(output)
                events = [json.loads(line.removeprefix(b'GUEST_MEDIA_EVENT ')) for line in output.splitlines()
                          if line.startswith(b'GUEST_MEDIA_EVENT ')]
                if name == 'nonzero':
                    result.update(check_rejection(events, case / 'app'))
                    result['passed'] = all(result[key] for key in ('explicit_error', 'rejected'))
                else:
                    result['passed'] = any(event['event'] == 'recording' and event['ok'] for event in events)
        result['cleanup'] = runner.cleanup_children()
        result['passed'] &= result['cleanup']['passed']
        results[name] = result
        print('REFERENCE_RECORD_COMMAND', name, result, flush=True)
    runner.save(root / 'result.json', results)
    return 0 if all(case['passed'] for case in results.values()) else 1


if __name__ == '__main__':
    raise SystemExit(main())
