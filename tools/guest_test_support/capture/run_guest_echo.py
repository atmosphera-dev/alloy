#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Phase 2C echo proof in guest views (plan 3.3).

Each case runs one alloy_guest_echo_probe under strace: EchoCapture bound
with AlloyCaptureBindGuestView, echo_probe.html in the guest reporting in
its title. The rules are echo_rules.py's, plus the guest lifetime checks on
the app's trace: the reference ring is created and unmapped once, the
detach is sent once (only for SetPlayoutReference(null)), and no reference
packet is sent after the binding's reference ended. The receipt is
<evidence>/echo-receipt.json. Usage: <out> <probe> <page> <evidence>
"""
import http.server
import json
from pathlib import Path
import re
import sys
import threading
import time

import echo_rules
from run_guest_microphone import Case, check_no_native
from guest_test_support.session import OwnedProcesses
import trace_coverage

CASES = {}
for d in (40, 150):
    CASES[f'off-{d}'] = (0, d, 'app', '')
    CASES[f'on-{d}'] = (1, d, 'app', '')
    CASES[f'noref-{d}'] = (1, d, 'none', '')
CASES.update({
    'reset-off': (0, 40, 'app', 'reset'), 'reset-on': (1, 40, 'app', 'reset'),
    'null-off': (0, 40, 'app', 'null'), 'null-on': (1, 40, 'app', 'null'),
    'unbind': (1, 40, 'app', 'unbind'), 'close': (1, 40, 'app', 'close'),
})


# The session envelope of a kCloseView message (protocol/session.h, type 10)
# as strace prints it.
CLOSE_VIEW = '"AGS1\\0\\1\\0\\n'


def sends(case, text, app):
    """The times of the app's successful sends containing |text|, in order;
    |app| tells the app's trace files from the guest's (which relay the
    same messages)."""
    rows = []
    for name, row in case.trace_rows(text):
        if (app(name) and ('sendmsg(' in row or 'sendto(' in row) and
                not row.rstrip().endswith('= -1')):
            rows.append(float(row.split()[0]))
    return sorted(rows)


def reference_lifetime(case, event, guest_pids):
    """The guest lifetime rules (echo_rules.judge_reference_lifetime) on the
    app's trace for |event|."""
    app = lambda name: not any(name == f'trace.{pid}' for pid in guest_pids)
    rings = []
    for name, row in case.trace_rows('alloy-microphone'):
        match = re.search(r'mmap\([^,]+, (\d+), PROT_READ\|PROT_WRITE, MAP_SHARED, .* = (0x[0-9a-f]+)$', row)
        if match and app(name):
            rings.append((int(match.group(1)), match.group(2)))
    # The reference ring (32 packets) is larger than the microphone's (16).
    size, start = max(rings) if rings else (0, '')
    unmaps = [float(row.split()[0]) for name, row in case.trace_rows(f'munmap({start}, {size})')
              if row.rstrip().endswith('= 0') and app(name)]
    ok, detail = echo_rules.judge_reference_lifetime(
        event, [s for s, _ in rings], unmaps,
        detaches=sends(case, 'playout-reference-detach', app),
        unbinds=sends(case, 'capture-unbind', app),
        close_views=sends(case, CLOSE_VIEW, app),
        packets=sends(case, 'playout-reference-packet', app))
    detail['ring_bytes'] = size
    return ok, detail


def run_case(name, out, probe, root, port):
    ec, delay, reference, event = CASES[name]
    case = Case(out, probe, root / name)
    receipt = {}
    try:
        case.wait('ready')
        assert case.wait('filesystem')['value'] == 'unavailable'
        case.send(f'bind {delay},{reference},{event}')
        assert case.wait('bound')['value'] == 'ok'
        case.send(f'navigate http://127.0.0.1:{port}/echo?ec={ec}&d={delay}&d2=150'
                  f'&mode={event or "segments"}')
        loaded = case.wait('load')
        assert loaded['value'] == '200', loaded
        if event == 'close':
            case.wait('close-request', timeout=60)
            case.send('close-view')
            case.wait('view-closed', timeout=30)
        else:
            row = case.wait('title', lambda e: e['value'].startswith('ALLOY_ECHO_RESULT '),
                            timeout=90)
            receipt['page'] = json.loads(row['value'].removeprefix('ALLOY_ECHO_RESULT '))
        # The fixture writes its counts once the timeline is written.
        deadline = time.monotonic() + 30
        while 'ALLOY_ECHO_WRITES' not in (case.folder / 'app.log').read_text(errors='replace'):
            assert time.monotonic() < deadline, 'no ALLOY_ECHO_WRITES'
            time.sleep(.1)
        processes = OwnedProcesses(case.process.pid, out)
        try:
            case.send('close')
            case.wait('closed')
            processes.exited()
            receipt['reaped'] = processes.members
        finally:
            processes.close()
    finally:
        case.finish()
    receipt['trace'] = trace_coverage.check_trace(case.folder, 'trace', case.folder / 'stderr.log',
                                                  case.process.pid, case.tracer)
    receipt['controls'] = check_no_native(case.folder)
    log = (case.folder / 'app.log').read_text(errors='replace').splitlines()
    receipt['log'] = [line for line in log if line.startswith('ALLOY_')]
    if event in ('null', 'unbind', 'close') and ec:
        guest_pids = [p['pid'] for p in receipt['reaped']]
        receipt['lifetime_ok'], receipt['lifetime'] = reference_lifetime(case, event, guest_pids)
    (case.folder / 'result.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print(name, receipt.get('page'), echo_rules.writes(log), receipt.get('lifetime'), flush=True)
    return receipt


def judge(runs):
    page = {name: run.get('page') or {} for name, run in runs.items()}
    receipt, ok = {}, True
    for d in (40, 150):
        passed, detail = echo_rules.judge_delay(page[f'off-{d}'], page[f'on-{d}'],
                                                page[f'noref-{d}'], 'no_reference')
        receipt[f'delay-{d}'] = detail
        ok &= passed
    passed, receipt['reset'] = echo_rules.judge_reset(page['reset-off'], page['reset-on'])
    ok &= passed
    passed, receipt['null'] = echo_rules.judge_null(page['null-off'], page['null-on'], guest=True)
    ok &= passed
    for name, reason in (('null', None), ('unbind', echo_rules.UNBOUND),
                         ('close', echo_rules.VIEW_CLOSED)):
        run = runs[name if name != 'null' else 'null-on']
        detail = receipt.setdefault(name, {})
        if reason is not None:
            passed, ending = echo_rules.judge_ending(run['log'], reason)
            detail['ending'] = ending
            ok &= passed
        detail['lifetime'] = run.get('lifetime')
        detail['writes'] = echo_rules.writes(run['log'])
        ok &= bool(run.get('lifetime_ok'))
    # check_trace raised for an incomplete trace; each run here is complete.
    receipt['complete_traces'] = all('trace_files' in run['trace'] for run in runs.values())
    ok &= receipt['complete_traces']
    return ok, receipt


class Page(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = self.server.page
        self.send_response(200)
        self.send_header('Content-Type', 'text/html; charset=utf-8')
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        self.wfile.write(body)


def main():
    out, probe, page, root = map(Path, sys.argv[1:5])
    root.mkdir()
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Page)
    server.page = page.read_bytes()
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    runs, errors = {}, []
    try:
        for name in sys.argv[5:] or CASES:
            try:
                runs[name] = run_case(name, out, probe, root, server.server_port)
            except Exception as error:
                errors.append(name)
                print(name, repr(error), flush=True)
    finally:
        server.shutdown()
        server.server_close()
        thread.join()
    if errors or set(runs) != set(CASES):
        print('GUEST_ECHO FAIL', errors, flush=True)
        return 1
    ok, receipt = judge(runs)
    receipt.update(view='guest', **{'pass': ok})
    (root / 'echo-receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print('GUEST_ECHO', 'PASS' if ok else 'FAIL', flush=True)
    return 0 if ok else 1


if __name__ == '__main__':
    raise SystemExit(main())
