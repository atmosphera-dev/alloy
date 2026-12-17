# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Cold guest process restarts and the persistent embedded-state comparison."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import select
import secrets
import signal
import socket
import subprocess
import threading
import traceback

from guest_lock_probe import (Members, abort_account, assert_no_runtime_entries,
                              disposable_account, inventory_equal, protected, role_of,
                              root_inventory, run as command)
from guest_test_support.scratch import scratch_receipt, scratch_reclaimed
from guest_test_support.session import Client
from profile_embedded import frame_helpers
from profile_inventory import observe_tree
from workspace import temp_path, validate_output, workspace_path

REPO = Path(__file__).resolve().parents[1]
W = workspace_path(REPO)
ROOTS = ('profile', 'home')


def save(path, value):
    path.write_text(json.dumps(value, indent=2)+'\n')


def snapshot(root, output, allow_races=False):
    return observe_tree(root, ROOTS, hashes=True, allow_races=allow_races,
                        report_path=output)


def line(process, seconds):
    ready, _, _ = select.select([process.stdout], [], [], seconds)
    assert ready, 'embedded browser driver barrier timed out'
    value = process.stdout.readline()
    assert value, 'embedded browser driver exited before barrier'
    return json.loads(value)


def process_identity(pid):
    # PID plus start ticks proves a real cold process, without kernel observers.
    fields = Path('/proc/'+str(pid)+'/stat').read_text().rsplit(')', 1)[1].split()
    return dict(pid=pid, start_ticks=int(fields[19]))


def persistent_phase(root, backing, phase, scope, marker, executable, out, fixture, helpers):
    root.mkdir()
    root_identity = {name:dict(device=(backing/name).stat().st_dev,
                               inode=(backing/name).stat().st_ino) for name in ROOTS}
    before = snapshot(backing, root/'before-observation.json')
    save(root/'before.json', before)
    env = dict(PATH=os.defpath, LANG='C.UTF-8', TMPDIR=str(temp_path(W)),
        ALLOY_PROFILE_URL='about:blank', ALLOY_PROFILE_ROOT=str(backing/'profile'),
        ALLOY_PROFILE_NETWORK='keep', ALLOY_PROFILE_PERSISTENT='1', ALLOY_PROFILE_EMBEDDED_SCOPE=scope,
        ALLOY_PROFILE_SELECTED_FILE=str(root/'unused-input'),
        ALLOY_PROFILE_OUTPUT_FILE=str(root/'unused-output'), HOME=str(backing/'home'))
    source = (REPO/'tools/profile_embedded_restart.mjs').read_text()
    source = source.replace('__CDP_HELPERS__', helpers).replace(
        '__EMBEDDED_FRAME_HELPERS__', frame_helpers())
    script = root/'driver.mjs'
    script.write_text(source)
    subprocess.run(['node', '--check', str(script)], check=True, timeout=20)
    with socket.socket() as reserve:
        reserve.bind(('127.0.0.1', 0))
        port = reserve.getsockname()[1]
    argv = [str(executable), '--off-screen-rendering-enabled', '--ozone-platform=headless',
            '--disable-gpu', '--disable-background-networking', '--remote-debugging-port='+str(port)]
    save(root/'argv.json', argv)
    browser = driver = None
    try:
        with (root/'stdio.log').open('xb') as log, (root/'driver.stderr').open('xb') as errors:
            browser = subprocess.Popen(argv, cwd=out, env=env, stdout=log,
                                       stderr=subprocess.STDOUT, start_new_session=True)
            driver = subprocess.Popen(['node', str(script), str(port),
                'http://127.0.0.1:'+str(fixture.server_port), 'persistent', scope, phase,
                marker, str(root/'stdio.log')], stdin=subprocess.PIPE,
                stdout=subprocess.PIPE, stderr=errors, text=True)
            live = line(driver, 150)
            save(root/'live.json', live)
            assert live['phase'] == 'live'
            events = [json.loads(v[14:]) for v in (root/'stdio.log').read_text().splitlines()
                      if v.startswith('PROFILE_EVENT ')]
            pid, = [v['pid'] for v in events if v['event'] == 'process']
            identity = process_identity(pid)
            assert identity['start_ticks'] > 0 and browser.poll() is None
            current = snapshot(backing, root/'live-observation.json', allow_races=True)
            save(root/'live-paths.json', current)
            # Section 6 row 8b requires a live marker scan, not only a final scan.
            save(root/'live-marker-scan.json', scan_markers(
                backing, marker, allow_vanished=True))
            driver.stdin.write('close\n')
            driver.stdin.flush()
            closed = line(driver, 30)
            save(root/'closed.json', closed)
            assert closed['phase'] == 'closed'
            driver.communicate(timeout=30)
            assert driver.returncode == 0
            browser.wait(timeout=60)
            assert browser.returncode == 0
        events = [json.loads(v[14:]) for v in (root/'stdio.log').read_text().splitlines()
                  if v.startswith('PROFILE_EVENT ')]
        assert len([v for v in events if v['event'] == 'created']) == len([
            v for v in events if v['event'] == 'closed']) == 2
        after = snapshot(backing, root/'after-observation.json')
        save(root/'after.json', after)
        save(root/'final-marker-scan.json', scan_markers(backing, marker))
        assert before != after and any(path.startswith('profile/') and row['kind'] == 'file'
                                       for path, row in after.items()), 'No persistent backing written'
        assert root_identity == {name:dict(device=(backing/name).stat().st_dev,
                                           inode=(backing/name).stat().st_ino) for name in ROOTS}
        result = dict(pass_=True, pid=pid, identity=identity, root_identity=root_identity,
                      actual=live['proof'], roots=str(backing), normal_exit=True,
                      embedded_marker_absent=True)
        save(root/'result.json', result)
        return result
    except BaseException:
        (root/'failure.txt').write_text(traceback.format_exc())
        raise
    finally:
        if driver is not None and driver.poll() is None:
            driver.terminate()
            driver.wait(timeout=15)
        if browser is not None and browser.poll() is None:
            os.killpg(browser.pid, signal.SIGTERM)
            browser.wait(timeout=15)


def scan_markers(backing, marker, *, allow_vanished=False, roots=ROOTS):
    scanned, vanished = 0, []
    for name in roots:
        for path in (backing/name).rglob('*'):
            if path.is_file() and not path.is_symlink():
                try:
                    # An open descriptor remains readable if a later atomic
                    # profile update unlinks its original directory entry.
                    with path.open('rb') as stream:
                        data = stream.read()
                except FileNotFoundError:
                    if not allow_vanished:
                        raise
                    vanished.append(str(path.relative_to(backing)))
                    continue
                scanned += 1
                assert marker.encode() not in data, ('embedded marker on disk', str(path))
    return dict(scanned_files=scanned, vanished=vanished,
                allow_vanished=allow_vanished, embedded_marker_absent=True)


def check_guest_inventory(roots, baseline, output):
    current = root_inventory(roots)
    save(output, current)
    inventory_equal(baseline, current)


def guest_page(client, url):
    client.send(f'create guest {url}')
    assert client.wait('guest', 'create-queued')['ok']
    ready = client.wait('guest', 'view-ready')
    queued = client.wait('guest', 'navigate-queued', lambda row: row['view'] == ready['view'])
    assert queued['ok'] and queued['request'] > 0, queued
    load = client.wait('guest', 'load', lambda row: row['view'] == ready['view']
                       and row['request'] == queued['request'])
    assert load['status'] == 200, load
    title = client.wait('guest', 'title', lambda row: row['view'] == ready['view']
                        and row['document'] == load['document']
                        and row['title'].startswith('ALLOY_RESTART_'))
    assert title['title'].startswith('ALLOY_RESTART_PASS '), title
    return json.loads(title['title'].removeprefix('ALLOY_RESTART_PASS '))


def guest_phase(out, root, prefix, account, mode, death, url, roots, baseline):
    root.mkdir()
    with Client(out, root/'sdk', launch_prefix=prefix, launch_environment=os.environ,
                abort_callback=lambda process: abort_account(account, process)) as client:
        report = client.start(policy='manual', mode=mode, required='data-writes-denied')
        protected(report)
        client.send('accept guest')
        client.active()
        page = guest_page(client, url)
        with Members(client.process.pid) as members:
            browser, = [row for row, _ in members.handles if role_of(row) == 'browser']
            supervisor, = [row for row, _ in members.handles if role_of(row) == 'supervisor']
            identity = process_identity(browser['pid'])
            scratch = scratch_receipt(supervisor['pid'])
            check_guest_inventory(roots, baseline, root/'live.json')
            if death == 'crash':
                assert members.kill('browser') == [identity['pid']]
                terminal = client.closed(reason='failed')
            else:
                client.send('close guest')
                terminal = client.closed()
            members.exited()
        client.finish()
    assert_no_runtime_entries(out)
    scratch_reclaimed(scratch)
    check_guest_inventory(roots, baseline, root/f'after-{death}.json')
    return dict(browser=identity, protection=report, scratch=scratch, page=page, terminal=terminal,
                signal='SIGKILL' if death == 'crash' else None)


def guest_restart(out, root, base, mode):
    root.mkdir()
    marker = 'ALLOY_STATE_'+secrets.token_hex(16)
    with disposable_account(root) as (account, home):
        tmp = home/'tmp'
        command(['sudo', '-n', '-u', account, 'mkdir', '-m', '0700', tmp])
        # Only HOME and the fixture's disk temp are supplied. Default XDG
        # locations are beneath HOME, and both system temp trees are observed.
        env = dict(PATH=os.defpath, LANG='C.UTF-8', HOME=str(home),
                   TMPDIR=str(tmp), LD_LIBRARY_PATH=str(out))
        prefix = ['sudo', '-n', '-u', account, 'env', '-i',
                  *(f'{key}={value}' for key, value in env.items())]
        save(root/'launch-environment.json', env)
        roots = (home, Path('/tmp'), Path('/var/tmp'))
        baseline = root_inventory(roots)
        save(root/'before.json', baseline)
        url = f'{base}/guest-embedded-restart?mode={mode}&marker={marker}'
        runs = [guest_phase(out, root/phase, prefix, account, mode, death, url, roots, baseline)
                for phase, death in (('writer', 'close'), ('after-close', 'crash'),
                                     ('after-crash', 'close'))]
        assert len({row['browser']['pid'] for row in runs}) == len(runs), runs
        assert len({row['browser']['start_ticks'] for row in runs}) == len(runs), runs
        if mode == 'memory':
            assert len({row['page']['cache_token'] for row in runs}) == len(runs), \
                'Guest process restart reused embedded HTTP cache'
        result = dict(mode=mode, runs=runs, unchanged_paths=len(baseline), pass_=True)
        save(root/'result.json', result)
    print('PASS guest-process-restart', mode, flush=True)
    return result


def run(out, evidence, fixture_type, helpers, scopes, *, include_guests=False):
    validate_output(W, out, REPO)
    assert os.environ['TMPDIR'] == str(temp_path(W))
    evidence.mkdir()
    print('PROFILE_RESTART_EVIDENCE', evidence, flush=True)
    executable = out/'alloy_profile_consumer'
    fixture = fixture_type(None, None, evidence, secure=False)
    server = threading.Thread(target=fixture.serve_forever)
    server.start()
    results = []
    try:
        guests = []
        if include_guests:
            base = f'http://127.0.0.1:{fixture.server_port}'
            for mode in ('memory', 'stateless'):
                guests.append(guest_restart(out, evidence/('guest-'+mode), base, mode))
        for scope in scopes:
            case = evidence/('persistent-'+scope)
            backing = case/'backing'
            backing.mkdir(parents=True)
            for name in ROOTS:
                (backing/name).mkdir()
            marker = 'ALLOY_STATE_'+secrets.token_hex(16)
            first = persistent_phase(case/'writer', backing, 'writer', scope, marker,
                                     executable, out, fixture, helpers)
            second = persistent_phase(case/'reader', backing, 'reader', scope, marker,
                                      executable, out, fixture, helpers)
            assert first['pid'] != second['pid']
            assert first['identity']['start_ticks'] != second['identity']['start_ticks']
            assert first['roots'] == second['roots'] == str(backing)
            assert first['root_identity'] == second['root_identity']
            old = first['actual']['observations']['network']['cache'][0]['cacheToken']
            new = second['actual']['observations']['networkBefore']['cache'][0]['cacheToken']
            assert old != new, 'process restart reused embedded HTTP cache'
            top = first['actual']['observations']['ordinary']
            reloaded = second['actual']['observations']['ordinary']
            assert reloaded['previous']['local'] == top['marker']
            assert reloaded['cdnToken'] == top['cdnToken']
            assert first['actual']['marker'] != top['marker']
            result = dict(mode='persistent', scope=scope, first_pid=first['pid'],
                          second_pid=second['pid'], same_roots=True, normal_exits=True,
                          embedded_marker_absent=True, pass_=True)
            results.append(result)
            save(evidence/'cases.json', results)
            print('PASS embedded-process-restart persistent', scope, flush=True)
        assert len(results) == len(scopes)
        result = dict(pass_=True, results=results, actual_process_restart=True,
                      guest_restarts=guests, ordinary_functional_and_restart=True,
                      encrypted_profile_verified=False, full_item6E_gate=False)
        save(evidence/'result.json', result)
        return result
    except BaseException:
        (evidence/'failure.txt').write_text(traceback.format_exc())
        raise
    finally:
        fixture.shutdown()
        server.join()
        fixture.server_close()
        paths = [p for p in sorted(evidence.rglob('*')) if p.is_file()
                 and not p.is_symlink() and p.name != 'SHA256SUMS']
        (evidence/'SHA256SUMS').write_text(''.join(hashlib.sha256(p.read_bytes()).hexdigest()+
            '  '+str(p.relative_to(evidence))+'\n' for p in paths))


def main():
    from profile_embedded import SCOPES
    from profile_probe import CDP_HELPERS, Fixture

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--expected-hostname', required=True)
    args = parser.parse_args()
    evidence = args.evidence.resolve()
    assert evidence.is_relative_to(W), evidence
    assert os.getuid() != 0 and os.uname().nodename == args.expected_hostname
    run(args.out.resolve(), evidence, Fixture, CDP_HELPERS, SCOPES, include_guests=True)
    print('PROFILE_EMBEDDED_RESTART_PASS', flush=True)


if __name__ == '__main__':
    main()
