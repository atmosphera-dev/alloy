#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Build-guest proof that deleting a site leaves no empty window on screen."""
import argparse
import json
import os
from pathlib import Path
import signal
import subprocess
import time

from workspace import PRIMARY, temp_path, validate_output, workspace_path
import profile_system_cache as system_cache

REPO = Path(__file__).resolve().parents[1]
W = workspace_path(REPO)
# (window kind, embedder refuses in DoClose) -> receipts the consumer must reach in order.
CASES = {
    'native-accepts': ('native', False, ('windows-open', 'deleted', 'window-closed', 'unrelated-window-open')),
    'native-refuses': ('native', True, ('windows-open', 'ordinary-close-refused', 'deleted',
                                        'window-closed', 'unrelated-window-open')),
    'views-accepts': ('views', False, ('windows-open', 'deleted', 'window-closed', 'unrelated-window-open',
                                       'late-window-stays-empty')),
    'views-refuses': ('views', True, ('windows-open', 'ordinary-close-refused', 'deleted',
                                      'embedder-window-kept', 'window-closed', 'unrelated-window-open',
                                      'late-window-stays-empty')),
}


def events(text):
    return tuple(line.removeprefix('WINDOWED_EVENT ') for line in text.splitlines()
                 if line.startswith('WINDOWED_EVENT '))


def run_case(out, evidence, name):
    """Run one embedder's window policy on its own display and profile."""
    kind, refuses, expected = CASES[name]
    root = evidence/name
    root.mkdir()
    for directory in ('home', 'config', 'data'):
        (root/directory).mkdir(mode=0o700)
    env = dict(os.environ, HOME=str(root/'home'), XDG_CONFIG_HOME=str(root/'config'),
               XDG_DATA_HOME=str(root/'data'), XDG_CACHE_HOME=str(system_cache.create(root)),
               XDG_RUNTIME_DIR=str(system_cache.create_runtime(root)),
               ALLOY_WINDOWED_PROFILE=str(root/'profile'), ALLOY_WINDOWED_KIND=kind,
               ALLOY_WINDOWED_CLAIMS='1' if refuses else '0')
    argv = ['xvfb-run', '-a', '-s', '-screen 0 1280x720x24',
            str(out/'alloy_windowed_retirement_consumer'), '--alloy-no-disk', '--ozone-platform=x11',
            '--disable-gpu', '--host-resolver-rules=MAP * 127.0.0.1']
    with (root/'consumer.log').open('x') as log:
        process = subprocess.Popen(argv, cwd=out, env=env, stdout=log, stderr=subprocess.STDOUT,
                                   start_new_session=True)
        try:
            code = process.wait(timeout=120)
        except subprocess.TimeoutExpired:
            code = None
        finally:
            if process.poll() is None:
                os.killpg(process.pid, signal.SIGKILL)
                process.wait(timeout=10)
    text = (root/'consumer.log').read_text()
    failure = [line for line in text.splitlines() if line.startswith('WINDOWED_FAIL ')]
    if code is None:
        failure.append('no completion after '+(events(text) or ('start',))[-1])
    passed = (code == 0 and events(text) == expected and not failure and
              'PASS windowed-retirement-consumer' in text)
    print(('PASS' if passed else 'FAIL'), 'windows-'+name, *failure, flush=True)
    return dict(case=name, passed=passed, exit=code, events=events(text), failure=failure)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--check', choices=['windows'], default='windows')
    parser.add_argument('--case', choices=CASES)
    parser.add_argument('--inside', action='store_true')
    args = parser.parse_args()
    out = args.out.resolve()
    validate_output(W, out, REPO)
    assert os.environ['TMPDIR'] == str(temp_path(W))
    if not args.inside:
        command = ['sudo', '-n', 'flock', '--wait', '1800', str(PRIMARY/'harness-run.lock'),
            'flock', '--wait', '1800', str(PRIMARY/'controller.lock'), 'unshare', '--net', '--fork',
            '/bin/sh', '-c', 'ip link set lo up && exec runuser -u builder -- "$@"', 'alloy-windows',
            'env', 'TMPDIR='+str(temp_path(W)), 'PYTHONDONTWRITEBYTECODE=1', 'python3',
            str(Path(__file__).resolve()), '--out', str(out), '--inside']
        if args.case:
            command += ['--case', args.case]
        return subprocess.run(['timeout', '--kill-after=30', '900', *command], timeout=940).returncode
    interfaces = json.loads(subprocess.check_output(['ip', '-j', 'addr'], text=True))
    assert [row['ifname'] for row in interfaces] == ['lo']
    evidence = W/'evidence'/('profile-windows-'+out.name+'-'+str(time.time_ns()))
    evidence.mkdir()
    print('WINDOWS_EVIDENCE', evidence, flush=True)
    results = [run_case(out, evidence, name) for name in ([args.case] if args.case else CASES)]
    passed = all(row['passed'] for row in results)
    (evidence/'result.json').write_text(json.dumps(dict(passed=passed, config=out.name, results=results), indent=2)+'\n')
    if passed:
        print('PASS windows', flush=True)
    return 0 if passed else 1


if __name__ == '__main__':
    raise SystemExit(main())
