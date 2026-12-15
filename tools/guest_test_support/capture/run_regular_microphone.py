#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Run the regular-view microphone probe on the m8 guest.

Each mode runs one probe browser. The probe binds the numbered-tone provider
with AlloyCaptureBindBrowser in OnAfterCreated and loads the page at once,
so every bound mode is also the regular "bind, then navigate at once" case
(Note (6)). The page prints its result; the provider prints its receipts
(ALLOY_LIFETIME_MIC_START/END), which are checked here per mode.
"""
import argparse
import json
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import subprocess
import threading

import trace_coverage

# alloy_capture_end_reason_t (public) values.
TRACK_STOPPED = 2
# The capture mode opens the default device, then the same device by exact
# ID; an unknown exact ID never reaches the provider.
STARTS = {'capture': 2}
DEFAULT_MODES = ['capture', 'consent-denied', 'mixed', 'unbound', 'camera', 'display']


def receipts(log, prefix):
    return [row[len(prefix):].split() for row in log if row.startswith(prefix)]


def verify(mode, log):
    """The provider's receipts for |mode|: True when they match."""
    starts = receipts(log, 'ALLOY_LIFETIME_MIC_START ')
    ends = receipts(log, 'ALLOY_LIFETIME_MIC_END ')
    faults = receipts(log, 'ALLOY_CAPTURE_FIXTURE_FAULT ')
    print(f'{mode} starts={starts} ends={ends} faults={faults}', flush=True)
    expected = STARTS.get(mode, 0)
    return not faults and len(starts) == expected and \
        sorted(ends) == sorted([[start[0], str(TRACK_STOPPED)] for start in starts])


def run_case(binary, url, mode, case, trace):
    """Runs one probe; returns its exit code (124 on timeout). Traced, the
    trace check's verdict is in <case>/trace-complete.json."""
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
            code = proc.wait(timeout=60)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, 9)
            proc.wait()
            code = 124
    if trace:
        trace_coverage.record_trace_check(case, 'syscalls', case / 'browser.log', proc.pid, tracer)
    return code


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

    with ThreadingHTTPServer(('127.0.0.1', 0), handler) as server:
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        success = True
        try:
            for index, mode in enumerate(args.modes):
                case = root / (mode if args.modes.count(mode) == 1 else f'{index:02d}-{mode}')
                case.mkdir(parents=True)
                url = (f'http://127.0.0.1:{server.server_port}/'
                       f'regular_microphone_probe.html?mode={mode}')
                code = run_case(binary, url, mode, case, args.trace)
                (case / 'exit.txt').write_text(f'{code}\n')
                log = (case / 'browser.log').read_text(errors='replace').splitlines()
                pages = [r for r in log if r.startswith('ALLOY_MIC_RESULT')]
                print(f'{mode} exit {code}: {pages}', flush=True)
                passed = any(r.startswith('ALLOY_MIC_RESULT PASS ') for r in pages)
                traced = not args.trace or json.loads(
                    (case / 'trace-complete.json').read_text())['ok']
                case_ok = code == 0 and passed and verify(mode, log) and traced
                print(f'{mode} {"PASS" if case_ok else "FAIL"}', flush=True)
                success &= case_ok
        finally:
            server.shutdown()
            thread.join()
    return 0 if success else 1


if __name__ == '__main__':
    raise SystemExit(main())
