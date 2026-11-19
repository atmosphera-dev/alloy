#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Exercise the native display consumer only on the assigned cloud guest."""
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from guest_test_support.media import visibility


def main():
    assert socket.gethostname() == 'alloy-gm-m4'
    work = Path('/home/builder/work/alloy')
    assert os.environ['TMPDIR'] == '/home/builder/work/tmp'
    root = work / 'support/m4/native'
    run = root / (sys.argv[1] if len(sys.argv) > 1 else 'proof')
    assert run.is_relative_to(root) and run == run.resolve()
    run.mkdir()
    runtime = run / 'run'
    runtime.mkdir(mode=0o700, exist_ok=True)
    env = dict(os.environ, XDG_RUNTIME_DIR=str(runtime), WAYLAND_DISPLAY='w')
    for key, leaf in [('HOME', 'home'), ('XDG_CONFIG_HOME', 'config'), ('XDG_CACHE_HOME', 'cache'),
                      ('XDG_DATA_HOME', 'data'), ('XDG_STATE_HOME', 'state')]:
        path = run / leaf
        path.mkdir(mode=0o700)
        env[key] = str(path)
    env.update(DBUS_SESSION_BUS_ADDRESS='disabled:', GSETTINGS_BACKEND='memory')
    configured_size = len(sys.argv) > 2 and sys.argv[2] == '--configured-size'
    outcomes = {}
    with (run / 'compositor.log').open('wb') as log:
        compositor = subprocess.Popen(['weston', '--backend=headless', '--renderer=pixman',
            '--width=1280', '--height=720', '--idle-time=0', '--no-config', '--socket=w',
            '--shell=kiosk' if configured_size else '--shell=desktop'],
            env=env, stdout=log, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + 20
            while not (runtime / 'w').exists():
                assert compositor.poll() is None and time.monotonic() < deadline, 'Cloud test compositor failed'
                time.sleep(.05)
            for name in ('normal', 'stopped-callbacks', 'resumed-callbacks'):
                stage = run / name
                stage.mkdir()
                with (stage / 'probe.log').open('wb') as output:
                    probe = subprocess.Popen([str(root / 'probe'), str(stage), '6'], env=env,
                        stdout=output, stderr=subprocess.STDOUT)
                    try:
                        if name != 'normal':
                            time.sleep(2)
                            compositor.send_signal(signal.SIGSTOP)
                            if name == 'resumed-callbacks':
                                time.sleep(1)
                                compositor.send_signal(signal.SIGCONT)
                        assert probe.wait(timeout=15) == 0, (name, (stage / 'probe.log').read_text())
                    finally:
                        compositor.send_signal(signal.SIGCONT)
                        if probe.poll() is None:
                            probe.terminate(); probe.wait(timeout=10)
                rows = [json.loads(line) for line in (stage / 'display.jsonl').read_text().splitlines()]
                check = visibility.inspect(rows)
                commits = {row['commit']: row for row in rows if row['event'] == 'surface-commit'}
                shown = [row for row in rows if row['event'] == 'presentation-feedback']
                assert len(shown) > 30, (name, len(shown))
                assert all(row['number'] == commits[row['commit']]['number'] for row in shown)
                assert len({row['number'] for row in shown}) > 30
                assert all(row['raw_ns'] > 0 and row['presented_app_us'] > 0 for row in shown)
                assert check['presentation_feedback']['count'] == len(shown)
                geometries = [dict(width=e['width'], height=e['height']) for e in rows if e['event'] == 'window-configure']
                assert geometries
                if configured_size:
                    assert dict(width=1280, height=720) in geometries, geometries
                if name != 'normal':
                    assert not check['valid'] and check['invalid_intervals'], (name, check)
                    assert any(i['end_app_us'] - i['start_app_us'] > 500000 for i in check['invalid_intervals'])
                # Synthetic compositor scheduling may have isolated delayed
                # callbacks. Keep those as INVALID, never weaken the analyser.
                outcomes[name] = dict(check, picture_ids_checked=True, configured_geometry=geometries,
                    scope='Cloud synthetic output: native surface/feedback logic only, not ark hardware acceptance')
        finally:
            compositor.send_signal(signal.SIGCONT)
            compositor.terminate(); compositor.wait(timeout=10)
    (work / 'evidence/wayland-native-proof.json').write_text(json.dumps(outcomes, indent=2) + '\n')
    for name, check in outcomes.items():
        print(name, 'feedback', check['presentation_feedback']['count'], 'validity', check['status'],
              'invalid_intervals', len(check['invalid_intervals']))


if __name__ == '__main__':
    main()
