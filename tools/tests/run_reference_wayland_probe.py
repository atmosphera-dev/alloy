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
from guest_test_support.media import suppression, visibility


def wait_for_recovery(probe, path, hidden, resumed, deadline):
    """Close on confirmed post-show feedback, not on a fixed capture duration. The window writes its
    log at the end, so this reads the events that the probe prints."""
    rows = []
    last_error = 'No post-show events observed'
    with path.open() as trace:
        while probe.poll() is None and time.monotonic() < deadline:
            while True:
                start = trace.tell()
                line = trace.readline()
                if not line.endswith('\n'):
                    trace.seek(start)
                    break
                rows.append(json.loads(line))
            if rows and rows[-1]['app_us'] > resumed:
                try:
                    proof = suppression.assert_classified(rows, hidden, resumed, confirmed=True)
                except AssertionError as error:
                    last_error = error
                else:
                    probe.stdin.close()
                    return proof
            time.sleep(.1)
    raise AssertionError(('Native probe never confirmed recovery', probe.poll(), last_error))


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
    configured_size = '--configured-size' in sys.argv[2:]
    source_updates = '--source-updates' in sys.argv[2:]
    outcomes = {}
    config = run / 'weston.ini'
    config.write_text('[core]\nrepaint-window=16\n')
    with (run / 'compositor.log').open('wb') as log:
        compositor = subprocess.Popen(['weston', '--backend=headless', '--renderer=pixman',
            '--width=1280', '--height=720', '--idle-time=0', '--config=' + str(config), '--socket=w',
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
                hidden = resumed = None
                supervised = name == 'resumed-callbacks'
                with (stage / 'probe.log').open('wb') as output:
                    # 20 Hz source against 60 Hz output includes both source
                    # commits and callback-only repaints. Arrival during a
                    # repaint may publish, but a new source waits for its own
                    # latch acknowledgement before another source replaces it.
                    probe = subprocess.Popen([str(root / 'probe'), str(stage / 'window'),
                        'until-stdin-closed' if supervised else '6', *(['20'] if source_updates else [])], env=env,
                        stdin=subprocess.PIPE if supervised else None, stdout=output, stderr=subprocess.STDOUT)
                    try:
                        if name != 'normal':
                            time.sleep(2)
                            hidden = suppression.hide(compositor)
                            if supervised:
                                time.sleep(1)
                                resumed = suppression.show(compositor)
                        deadline = time.monotonic() + 15
                        if supervised:
                            confirmation = wait_for_recovery(probe, stage / 'probe.log', hidden, resumed, deadline)
                        assert probe.wait(timeout=max(0, deadline - time.monotonic())) == 0, (name, (stage / 'probe.log').read_text())
                        ended = suppression.app_us()
                    finally:
                        compositor.send_signal(signal.SIGCONT)
                        if probe.poll() is None:
                            probe.terminate(); probe.wait(timeout=10)
                        if probe.stdin is not None:
                            probe.stdin.close()
                rows = [json.loads(line) for line in (stage / 'window/display.jsonl').read_text().splitlines()]
                check = visibility.inspect(rows)
                commits = {row['commit']: row for row in rows if row['event'] == 'surface-commit'}
                shown = [row for row in rows if row['event'] == 'presentation-feedback']
                assert len(shown) > 30, (name, len(shown))
                assert all(row['number'] == commits[row['commit']]['number'] for row in shown)
                assert len({row['number'] for row in shown}) > 30
                assert all(row['raw_ns'] > 0 and row['presented_app_us'] > 0 for row in shown)
                assert all(row['presented_app_us'] >= row['reference_app_us'] + row['mapping_uncertainty_us']
                           for row in shown), 'A picture was presented before its source reference'
                assert check['presentation_feedback']['count'] == len(shown)
                pending_callback, pending_source, updates = None, None, 0
                for row in rows:
                    if row['event'] == 'surface-commit':
                        if row.get('source_update'):
                            assert pending_source is None, ('Unlatched source was overwritten', row)
                            pending_source = row['commit']
                        if row.get('callback_pending'):
                            assert pending_callback is not None, row
                            updates += 1
                        else:
                            assert pending_callback is None, row
                            pending_callback = row['commit']
                    elif row['event'] == 'frame-callback':
                        assert row['commit'] == pending_callback, row
                        pending_callback = None
                    elif row['event'] == 'source-latched':
                        assert row['commit'] == pending_source, row
                        pending_source = None
                if source_updates:
                    assert updates > 0, ('Source updates blocked by pending repaint callback', name, updates)
                geometries = [dict(width=e['width'], height=e['height']) for e in rows if e['event'] == 'window-configure']
                assert geometries
                if configured_size:
                    assert dict(width=1280, height=720) in geometries, geometries
                if hidden is not None:
                    check['suppression'] = suppression.assert_classified(rows, hidden, resumed, end=ended)
                    if supervised:
                        check['suppression']['confirmed_resumed'] = confirmation['resumed']
                # Synthetic compositor scheduling may have isolated delayed
                # callbacks. Keep those as INVALID, never weaken the analyser.
                outcomes[name] = dict(check, picture_ids_checked=True, configured_geometry=geometries,
                    source_updates_while_callback_pending=updates, at_most_one_callback=True,
                    source_latch_ownership=True,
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
