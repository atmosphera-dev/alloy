#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Phase 2C echo proof in regular views (plan 3.3).

Each case runs one alloy_regular_echo_probe: EchoCapture bound with
AlloyCaptureBindBrowser, echo_probe.html measuring the processed microphone.
The rules are echo_rules.py's; the receipt is <evidence>/echo-receipt.json.
"""
import argparse
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess
import threading

import echo_rules
import trace_coverage

# name: (echoCancellation, delay ms, reference, event)
CASES = {}
for d in (40, 150):
    CASES[f'off-{d}'] = (0, d, 'app', '')
    CASES[f'on-{d}'] = (1, d, 'app', '')
    CASES[f'silence-{d}'] = (1, d, 'silence', '')
CASES.update({
    'reset-off': (0, 40, 'app', 'reset'), 'reset-on': (1, 40, 'app', 'reset'),
    'null-off': (0, 40, 'app', 'null'), 'null-on': (1, 40, 'app', 'null'),
    'unbind': (1, 40, 'app', 'unbind'), 'close': (1, 40, 'app', 'close'),
})


def page_url(port, ec, delay, event):
    return (f'http://127.0.0.1:{port}/echo_probe.html?ec={ec}&d={delay}&d2=150'
            f'&mode={event or "segments"}')


def run_case(binary, port, name, folder):
    """One probe run: (page result or None, the probe's output lines)."""
    ec, delay, reference, event = CASES[name]
    folder.mkdir(parents=True)
    command = [str(binary), page_url(port, ec, delay, event),
               f'{delay},{reference},{event}', str(folder), '--disable-gpu',
               '--disable-background-networking', '--no-sandbox']
    with (folder / 'browser.log').open('w') as out:
        command[:0] = [trace_coverage.STRACE, '-D', '-ff', '-yy', '-ttt', '-s', '512',
                       '-e', 'trace=%file,%network,%process', '-o', str(folder / 'syscalls')]
        proc = subprocess.Popen(command, stdout=out, stderr=out, start_new_session=True)
        tracer = trace_coverage.tracer_of(proc.pid, timeout=30)
        try:
            code = proc.wait(timeout=90)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, 9)
            proc.wait()
            code = 124
    (folder / 'exit.txt').write_text(f'{code}\n')
    traced = trace_coverage.record_trace_check(
        folder, 'syscalls', folder / 'browser.log', proc.pid, tracer)
    log = (folder / 'browser.log').read_text(errors='replace').splitlines()
    rows = [line for line in log if line.startswith('ALLOY_ECHO_RESULT ')]
    result = json.loads(rows[-1].removeprefix('ALLOY_ECHO_RESULT ')) if rows else None
    print(name, f'exit {code}', result, echo_rules.writes(log), flush=True)
    return code if traced else 1, result, log


def judge(runs):
    """The plan's rules over every case: (ok, receipt)."""
    page = {name: (run[1] or {}) for name, run in runs.items()}
    receipt, ok = {}, True
    for d in (40, 150):
        passed, detail = echo_rules.judge_delay(page[f'off-{d}'], page[f'on-{d}'],
                                                page[f'silence-{d}'], 'silence')
        receipt[f'delay-{d}'] = detail
        ok &= passed
    passed, receipt['reset'] = echo_rules.judge_reset(page['reset-off'], page['reset-on'])
    ok &= passed
    passed, receipt['null'] = echo_rules.judge_null(page['null-off'], page['null-on'], guest=False)
    ok &= passed
    for name, reason in (('unbind', echo_rules.UNBOUND), ('close', echo_rules.VIEW_CLOSED)):
        passed, receipt[name] = echo_rules.judge_ending(runs[name][2], reason)
        receipt[name]['writes'] = echo_rules.writes(runs[name][2])
        ok &= passed
    receipt['exits'] = {name: run[0] for name, run in runs.items()}
    ok &= all(code == 0 for code in receipt['exits'].values())
    return ok, receipt


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('evidence', type=Path)
    parser.add_argument('--binary', type=Path, required=True)
    args = parser.parse_args()
    fixtures = Path(__file__).resolve().parents[1]
    binary = args.binary.resolve()

    def handler(*a, **kw):
        return SimpleHTTPRequestHandler(*a, directory=fixtures, **kw)

    with ThreadingHTTPServer(('127.0.0.1', 0), handler) as server:
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            runs = {name: run_case(binary, server.server_port, name, args.evidence / name)
                    for name in CASES}
        finally:
            server.shutdown()
            thread.join()
    ok, receipt = judge(runs)
    receipt['view'] = 'regular'
    receipt['pass'] = ok
    (args.evidence.parent / 'echo-receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print('REGULAR_ECHO', 'PASS' if ok else 'FAIL', flush=True)
    return 0 if ok else 1


if __name__ == '__main__':
    raise SystemExit(main())
