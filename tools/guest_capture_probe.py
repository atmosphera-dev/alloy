#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Build and run the regular and guest capture SDK boundary matrices."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

from guest_test_support.sdk_compile import compile_consumer
from workspace import temp_path, validate_output, workspace_path

TOOLS = Path(__file__).resolve().parent
FIXTURES = TOOLS / 'guest_test_support'
RUNNERS = FIXTURES / 'capture'
WORK = workspace_path(TOOLS.parent)

FEATURES = ('microphone', 'camera', 'display', 'echo', 'peer', 'enumerate')
GUEST_PAGES = {
    'microphone': 'regular_microphone_probe.html',
    'echo': 'echo_probe.html',
    'peer': 'peer_probe.html',
    'enumerate': 'enumerate_probe.html',
}
REGULAR_CAMERA = (
    'capture', 'unsupported-format', 'unbound', 'consent-denied', 'mixed',
    'display-unbound', 'stale', 'lifetime-stop', 'lifetime-navigate',
    'lifetime-cancel', 'lifetime-utility', 'lifetime-stop-then-navigate',
    'lifetime-close', 'lifetime-renderer-kill', 'unbind', 'app-end', 'revoke',
    'mic-unbind', 'mic-app-end', 'mic-revoke', 'start-busy', 'start-not-found',
    'start-not-allowed', 'start-error', 'started-retry', 'mic-start-busy',
    'mic-start-not-found', 'mic-start-not-allowed', 'mic-start-error',
    'mic-started-retry', 'combined', 'combined-reuse', 'combined-exact',
    'combined-start-fail', 'writes', 'mic-writes', 'removal', 'mic-removal',
    'mic-mute', 'pick-other', 'reconfigure', 'reconfigure-abort',
)
SMOKE_MODES = {
    'microphone': ('capture',), 'camera': ('capture',),
    'display': ('capture', 'audio', 'capture+tracer-killed'),
    'peer': ('av', 'av+tracer-killed'),
    'enumerate': ('granted', 'granted+tracer-killed'),
}
# The existing regular-view controls allow output discovery in these cases:
# failed Pulse connects and ALSA control opens, never capture device access.
OUTPUT_DISCOVERY = {
    'camera': ('unbound',),
    'peer': ('av', 'av+tracer-killed'),
    'enumerate': ('unbound', 'ungranted', 'granted', 'revoke', 'granted+tracer-killed'),
}


def run_logged(command, log, cwd, env):
    with log.open('x') as stream:
        result = subprocess.run(command, cwd=cwd, env=env, stdout=stream, stderr=subprocess.STDOUT)
    if result.returncode:
        raise RuntimeError(f'{command[0]} exited {result.returncode}; see {log}')


def run_boundary(view, feature, smoke, out, evidence, env):
    name = f'{view}_{feature}_probe'
    root = evidence / name
    root.mkdir()
    binary = out / f'alloy_{name}'
    compile_consumer(FIXTURES / f'{name}.cc', binary, out, root)
    with binary.open('rb') as stream:
        digest = hashlib.file_digest(stream, 'sha256').hexdigest()
    script = RUNNERS / f'run_{view}_{feature}.py'
    cases = root / 'cases'
    modes = SMOKE_MODES.get(feature, ()) if smoke else ()
    if view == 'regular':
        if feature == 'camera' and not smoke:
            modes = REGULAR_CAMERA
        command = ['xvfb-run', '-a', sys.executable, script, cases, '--binary', binary]
        if feature != 'echo':
            command += ['--trace']
        if modes:
            command += ['--modes', *modes]
    else:
        templates = [FIXTURES / GUEST_PAGES[feature]] if feature in GUEST_PAGES else []
        command = [sys.executable, script, out, binary, *templates, cases, *modes]
    run_logged(command, root / 'consumer.log', out, env)
    if view == 'regular':
        run_logged([sys.executable, RUNNERS / 'check_no_native.py', root,
                    '--enumeration', *OUTPUT_DISCOVERY.get(feature, ())],
                   root / 'no-native.log', out, env)
    case_count = sum(path.is_dir() for path in cases.iterdir())
    if not case_count:
        raise RuntimeError(f'{name} completed without case evidence: {cases}')
    print(f'{view} {feature}: {case_count} cases', flush=True)
    return {'cases': case_count, 'binary_sha256': digest}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--check', choices=('all', 'smoke'), default='all')
    provisioned = WORK / 'strace/bin/strace'
    parser.add_argument('--strace', default=os.environ.get(
        'M8_STRACE', str(provisioned) if provisioned.is_file() else 'strace'))
    args = parser.parse_args()
    out = args.out.resolve()
    validate_output(WORK, out, TOOLS.parent)
    evidence = args.evidence.resolve()
    tmp = temp_path(WORK)
    if not evidence.is_relative_to(WORK) or Path(os.environ['TMPDIR']).resolve() != tmp:
        parser.error(f'evidence must be under {WORK} and TMPDIR must be {tmp}')
    tracer = shutil.which(args.strace)
    if not tracer:
        parser.error(f'cannot find strace: {args.strace}')
    evidence.mkdir(parents=True)
    env = dict(os.environ, M8_STRACE=str(Path(tracer).resolve()), PYTHONPATH=str(TOOLS),
               LD_LIBRARY_PATH=str(out), PYTHONDONTWRITEBYTECODE='1')
    run_logged([sys.executable, '-m', 'unittest', 'discover', '-s', RUNNERS, '-v'],
               evidence / 'units.log', out, env)
    results = {}
    for feature in FEATURES:
        for view in ('regular', 'guest'):
            results[f'{view}-{feature}'] = run_boundary(
                view, feature, args.check == 'smoke', out, evidence, env)
    (evidence / 'results.json').write_text(json.dumps(results, indent=2) + '\n')
    print('GUEST_CAPTURE_PASS' if args.check == 'all' else 'GUEST_CAPTURE_SMOKE_PASS',
          sum(result['cases'] for result in results.values()), flush=True)


if __name__ == '__main__':
    main()
