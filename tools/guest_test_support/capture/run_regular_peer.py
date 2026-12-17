#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Phase 2C WebRTC loopback peer proof in regular views (plan 3.4).

Runs 'av' (microphone + camera), 'display' (display video) and the Note (8)
negative control 'av+tracer-killed' under strace, checking peer_rules.py
and complete trace coverage.
"""
import argparse
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess
import threading

import peer_rules
import trace_coverage

DEFAULT_MODES = ['ungranted', 'revoke', 'av', 'display', 'av+tracer-killed']

JUDGES = {
    'av': peer_rules.judge_av,
    'display': peer_rules.judge_display,
    'ungranted': peer_rules.judge_ungranted,
    'revoke': peer_rules.judge_revoke,
}


def check_no_mdns(case_dir, prefix):
    hits = []
    for path in sorted(case_dir.glob(f'{prefix}.*')):
        for row in path.read_text(errors='replace').splitlines():
            if '224.0.0.251' in row or 'ff02::fb' in row or 'htons(5353)' in row:
                hits.append(f'{path.name}: {row[:160]}')
    return hits


def run_case(binary, url, spec, case, trace):
    mode, tracer_killed = trace_coverage.split_mode(spec)
    command = [str(binary), url, mode, str(case), '--disable-gpu',
               '--disable-background-networking', '--no-sandbox']
    if trace:
        command[:0] = [trace_coverage.STRACE, '-D', '-ff', '-yy', '-ttt', '-s', '512',
                       '-e', 'trace=%file,%network,%process,%ipc',
                       '-o', str(case / 'syscalls')]
    with (case / 'browser.log').open('w') as out:
        proc = subprocess.Popen(command, stdout=out, stderr=out, start_new_session=True)
        tracer = trace_coverage.tracer_of(proc.pid, timeout=30) if trace else None
        try:
            if tracer_killed:
                trace_coverage.kill_tracer_on_row(case / 'browser.log',
                                                  'ALLOY_PEER_START ', proc, tracer)
            code = proc.wait(timeout=90)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, 9)
            proc.wait()
            code = 124
    (case / 'exit.txt').write_text(f'{code}\n')
    traced = True
    mdns_hits = []
    if trace:
        traced = trace_coverage.record_trace_check(
            case, 'syscalls', case / 'browser.log', proc.pid, tracer, tracer_killed)
        mdns_hits = check_no_mdns(case, 'syscalls')
    log = (case / 'browser.log').read_text(errors='replace').splitlines()
    rows = [line for line in log if line.startswith('ALLOY_PEER_RESULT ')]
    result = json.loads(rows[-1].removeprefix('ALLOY_PEER_RESULT ')) if rows else None
    faults = [line for line in log if 'ALLOY_CAPTURE_FIXTURE_FAULT' in line]
    rules_ok, detail = JUDGES[mode](result)
    case_ok = code == 0 and not faults and not mdns_hits and rules_ok and traced
    print(spec, f'exit={code}', f'rules={rules_ok}', f'traced={traced}',
          f'mdns={len(mdns_hits)}', f'faults={len(faults)}', flush=True)
    return case_ok, {'exit': code, 'rules_ok': rules_ok, 'traced': traced,
                     'mdns_hits': mdns_hits[:3], 'faults': faults, 'detail': detail}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('evidence', type=Path)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--trace', action='store_true')
    parser.add_argument('--modes', nargs='+', default=DEFAULT_MODES)
    args = parser.parse_args()
    fixtures = Path(__file__).resolve().parents[1]
    binary = args.binary.resolve()
    root = args.evidence.resolve()

    def handler(*a, **kw):
        return SimpleHTTPRequestHandler(*a, directory=fixtures, **kw)

    receipt = {'view': 'regular', 'cases': {}}
    ok = True
    with ThreadingHTTPServer(('127.0.0.1', 0), handler) as server:
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            for spec in args.modes:
                mode, _ = trace_coverage.split_mode(spec)
                case = root / spec
                case.mkdir(parents=True)
                url = f'http://127.0.0.1:{server.server_port}/peer_probe.html?mode={mode}'
                case_ok, detail = run_case(binary, url, spec, case, args.trace)
                receipt['cases'][spec] = detail
                ok &= case_ok
        finally:
            server.shutdown()
            thread.join()
    receipt['pass'] = ok
    (root.parent / 'peer-receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print('REGULAR_PEER', 'PASS' if ok else 'FAIL', flush=True)
    return 0 if ok else 1


if __name__ == '__main__':
    raise SystemExit(main())
