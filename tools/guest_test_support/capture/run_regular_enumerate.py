#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""M8 Gap 2 (Clarification 9) enumerateDevices() and devicechange proof in regular views.

Runs 'unbound', 'ungranted', 'granted', 'revoke' and Note (8) negative control
'granted+tracer-killed' under strace, checking enumerate_rules.py and complete
trace coverage.
"""
import argparse
from http.server import BaseHTTPRequestHandler
import json
import os
from pathlib import Path
import queue
import subprocess
import threading
import urllib.parse

from guest_test_support.ending_server import EndingServer
from guest_test_support.report_token import ReportToken
import enumerate_rules
import trace_coverage

DEFAULT_MODES = ['unbound', 'ungranted', 'granted', 'revoke', 'granted+tracer-killed']

JUDGES = {
    'unbound': enumerate_rules.judge_unbound,
    'ungranted': enumerate_rules.judge_ungranted,
    'granted': enumerate_rules.judge_granted,
    'revoke': enumerate_rules.judge_revoke,
}


def run_case(binary, page_bytes, spec, case, trace):
    mode, tracer_killed = trace_coverage.split_mode(spec)
    ack_queue = queue.Queue()
    proc_holder = {'proc': None}
    reports = ReportToken()
    page_bytes = reports.page(page_bytes)
    stash_holder = {'body': b'null'}
    lines = []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            parsed = urllib.parse.urlparse(self.path)
            if parsed.path in ('/stash', '/result') and not reports.admit(
                    self, urllib.parse.parse_qs(parsed.query).get('report', [''])[0]):
                return
            if parsed.path == '/stash':
                length = int(self.headers.get('Content-Length', '0'))
                stash_holder['body'] = self.rfile.read(length)
                self.send_response(200)
                self.send_header('Content-Length', '2')
                self.end_headers()
                self.wfile.write(b'ok')
                return
            if parsed.path == '/result':
                length = int(self.headers.get('Content-Length', '0'))
                self.rfile.read(length)
                self.send_response(200)
                self.send_header('Content-Length', '2')
                self.end_headers()
                self.wfile.write(b'ok')
                return
            self.send_response(404)
            self.end_headers()

        def do_GET(self):
            parsed = urllib.parse.urlparse(self.path)
            if parsed.path == '/stash':
                body = stash_holder['body']
                self.send_response(200)
                self.send_header('Content-Type', 'application/json')
                self.send_header('Content-Length', str(len(body)))
                self.send_header('Cache-Control', 'no-store')
                self.end_headers()
                self.wfile.write(body)
                return
            if parsed.path == '/action':
                qs = urllib.parse.parse_qs(parsed.query)
                name = qs.get('name', [''])[0]
                proc = proc_holder['proc']
                if not proc or not name:
                    self.send_response(400)
                    self.end_headers()
                    return
                proc.stdin.write(f'action {name}\n')
                proc.stdin.flush()
                try:
                    ack = ack_queue.get(timeout=30)
                except queue.Empty:
                    ack = 'timeout'
                body = ack.encode()
                self.send_response(200 if ack.endswith(' ok') else 500)
                self.send_header('Content-Type', 'text/plain')
                self.send_header('Content-Length', str(len(body)))
                self.send_header('Cache-Control', 'no-store')
                self.end_headers()
                self.wfile.write(body)
                return
            self.send_response(200)
            self.send_header('Content-Type', 'text/html; charset=utf-8')
            self.send_header('Content-Length', str(len(page_bytes)))
            self.send_header('Cache-Control', 'no-store')
            self.end_headers()
            self.wfile.write(page_bytes)

    with EndingServer(('127.0.0.1', 0), Handler) as server:
        srv_thread = threading.Thread(target=server.serve_forever, daemon=True)
        srv_thread.start()
        url = f'http://127.0.0.1:{server.server_port}/enumerate_probe.html?mode={mode}'
        command = [str(binary), url, mode, str(case), '--disable-gpu',
                   '--disable-background-networking', '--no-sandbox']
        if trace:
            command[:0] = [trace_coverage.STRACE, '-D', '-ff', '-yy', '-ttt', '-s', '512',
                           '-e', 'trace=%file,%network,%process,%ipc',
                           '-o', str(case / 'syscalls')]
        log_path = case / 'browser.log'
        with log_path.open('w') as log_out, (case / 'stderr.log').open('w') as err_out:
            proc = subprocess.Popen(
                command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=err_out, text=True, bufsize=1, start_new_session=True)
            proc_holder['proc'] = proc

            def reader():
                for line in proc.stdout:
                    log_out.write(line)
                    log_out.flush()
                    s = line.rstrip('\n')
                    lines.append(s)
                    if s.startswith('ALLOY_ENUM_ACK '):
                        ack_queue.put(s.removeprefix('ALLOY_ENUM_ACK '))

            rd = threading.Thread(target=reader, daemon=True)
            rd.start()
            tracer = trace_coverage.tracer_of(proc.pid, timeout=30) if trace else None
            try:
                if tracer_killed:
                    trace_coverage.kill_tracer_on_row(
                        log_path, 'ALLOY_ENUM_START ', proc, tracer)
                code = proc.wait(timeout=90)
            except subprocess.TimeoutExpired:
                os.killpg(proc.pid, 9)
                proc.wait()
                code = 124
            finally:
                try:
                    proc.stdin.close()
                except OSError:
                    pass
                rd.join(timeout=10)
        server.shutdown()
        srv_thread.join(timeout=10)

    (case / 'exit.txt').write_text(f'{code}\n')
    traced = True
    if trace:
        traced = trace_coverage.record_trace_check(
            case, 'syscalls', case / 'stderr.log', proc.pid, tracer, tracer_killed)
    rows = [line for line in lines if line.startswith('ALLOY_ENUM_RESULT ')]
    result = json.loads(rows[-1].removeprefix('ALLOY_ENUM_RESULT ')) if rows else None
    faults = [line for line in lines if 'ALLOY_CAPTURE_FIXTURE_FAULT' in line]
    rules_ok, detail = JUDGES[mode](result)
    case_ok = code == 0 and not faults and rules_ok and traced and not reports.refused
    print(spec, f'exit={code}', f'rules={rules_ok}', f'traced={traced}',
          f'faults={len(faults)}', f'refused_reports={reports.refused}', flush=True)
    return case_ok, {'exit': code, 'rules_ok': rules_ok, 'traced': traced,
                     'faults': faults, 'detail': detail, 'result': result}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('evidence', type=Path)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--trace', action='store_true')
    parser.add_argument('--modes', nargs='+', default=DEFAULT_MODES)
    args = parser.parse_args()
    page_bytes = (Path(__file__).resolve().parents[1] / 'enumerate_probe.html').read_bytes()
    binary = args.binary.resolve()
    root = args.evidence.resolve()

    receipt = {'view': 'regular', 'cases': {}}
    ok = True
    for spec in args.modes:
        case = root / spec
        case.mkdir(parents=True)
        case_ok, detail = run_case(binary, page_bytes, spec, case, args.trace)
        receipt['cases'][spec] = detail
        ok &= case_ok
    receipt['pass'] = ok
    (root.parent / 'enumerate-receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print('REGULAR_ENUMERATE', 'PASS' if ok else 'FAIL', flush=True)
    return 0 if ok else 1


if __name__ == '__main__':
    raise SystemExit(main())
