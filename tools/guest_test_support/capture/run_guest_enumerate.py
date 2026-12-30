#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""M8 Gap 2 (Clarification 9) enumerateDevices() and devicechange proof in guest views.

Runs 'unbound', 'ungranted', 'granted', 'revoke' and Note (8) negative control
'granted+tracer-killed' under strace, checking enumerate_rules.py, complete
trace coverage, and zero native device/audio/portal/screen access.
Usage: run_guest_enumerate.py <out> <probe> <page> <evidence> [modes...]
"""
import http.server
import json
from pathlib import Path
import queue
import re
import subprocess
import sys
import threading
import time
import urllib.parse

from guest_test_support.display import environment
from guest_test_support.report_token import ReportToken
from guest_test_support.session import OwnedProcesses
import enumerate_rules
import trace_coverage

DEFAULT_MODES = ['unbound', 'ungranted', 'granted', 'revoke', 'granted+tracer-killed']

JUDGES = {
    'unbound': enumerate_rules.judge_unbound,
    'ungranted': enumerate_rules.judge_ungranted,
    'granted': enumerate_rules.judge_granted,
    'revoke': enumerate_rules.judge_revoke,
}


def parse_event(line, prefix):
    try:
        return json.loads(line.removeprefix(prefix))
    except ValueError:
        return {'event': 'garbled', 'document': '', 'value': line.rstrip('\n')}


class Case:
    def __init__(self, out, probe, folder):
        self.folder = folder
        self.env = environment(folder, out)
        self.events = []
        self.queue = queue.Queue()
        self.acks = queue.Queue()
        trace = [trace_coverage.STRACE, '-D', '-ff', '-ttt', '-yy', '-s', '768',
                 '-e', 'trace=%file,%network,%process,%ipc,write,writev,memfd_create,mmap,munmap,close',
                 '-o', str(folder / 'trace')]
        self.stdout = (folder / 'app.log').open('x')
        self.stderr = (folder / 'stderr.log').open('x')
        self.process = subprocess.Popen(
            trace + [str(probe), '--ozone-platform=headless',
                     '--use-gl=angle', '--use-angle=swiftshader',
                     '--disable-background-networking'],
            cwd=out, env=self.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=self.stderr, text=True, bufsize=1)
        self.tracer = trace_coverage.tracer_of(self.process.pid, timeout=30)
        self.thread = threading.Thread(target=self.read, daemon=True)
        self.thread.start()

    def read(self):
        for line in self.process.stdout:
            self.stdout.write(line)
            self.stdout.flush()
            if line.startswith('ENUM_EVENT '):
                ev = parse_event(line, 'ENUM_EVENT ')
                if ev.get('event') == 'ack':
                    self.acks.put(ev.get('value', ''))
                else:
                    self.queue.put(ev)
        self.queue.put(None)

    def send(self, command):
        self.process.stdin.write(command + '\n')
        self.process.stdin.flush()

    def wait(self, event, predicate=lambda e: True, timeout=45, start=0):
        deadline = time.monotonic() + timeout
        while True:
            for row in self.events[start:]:
                assert row['event'] != 'error', row
                assert row['event'] != 'garbled', ('garbled output line', row['value'])
                if row['event'] == event and predicate(row):
                    return row
            left = deadline - time.monotonic()
            assert left > 0, (self.folder, event, self.events[-10:])
            try:
                row = self.queue.get(timeout=min(left, 1))
            except queue.Empty:
                continue
            assert row is not None, (self.folder, event, self.process.poll())
            self.events.append(row)

    def finish(self):
        if self.process.poll() is None:
            try:
                self.process.stdin.close()
            except BrokenPipeError:
                pass
        try:
            rc = self.process.wait(timeout=30)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
            raise
        finally:
            self.thread.join(timeout=10)
            self.stdout.close()
            self.stderr.close()
        assert rc == 0, (self.folder, rc)


def check_no_native(folder):
    device = re.compile(r'/dev/(snd(?:/|"|>)|video[0-9]*|v4l(?:/|"|>)|media[0-9]+|dsp(?:[0-9]+)?(?:"|>))', re.I)
    native = re.compile(r'(sun_path=|<(?:UNIX|socket)[^>]*)(?:[^"\n]{0,200})(?:pulse|pipewire|jackd)|org\.freedesktop\.(?:portal|impl\.portal)', re.I)
    screen = re.compile(r'connect\(.*(?:X11-unix|wayland-)|^[0-9.]+ (?:shmget|shmat)\(')
    traces = sorted(folder.glob('trace.*'))
    assert traces
    coverage = []
    for path in traces:
        data = path.read_text(errors='replace')
        hits = [row for row in data.splitlines()
                if device.search(row) or native.search(row) or screen.search(row)]
        assert not hits, (path, hits[:5])
        coverage += [(path.name, row) for row in data.splitlines() if 'execve(' in row]
    assert any('alloy_guest_host' in row for _, row in coverage), coverage
    assert any('alloy_guest_engine' in row for _, row in coverage), coverage
    return {'trace_threads': len(traces), 'native_device_service_or_screen_accesses': 0}


def run_case(spec, out, probe, page_bytes, root):
    mode, tracer_killed = trace_coverage.split_mode(spec)
    case = Case(out, probe, root / spec)
    reports = ReportToken()
    page_bytes = reports.page(page_bytes)
    stash_holder = {'body': b'null'}
    result_holder = {'body': None}

    class Handler(http.server.BaseHTTPRequestHandler):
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
                result_holder['body'] = self.rfile.read(length)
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
                case.send(f'action {name}')
                try:
                    ack = case.acks.get(timeout=30)
                except queue.Empty:
                    ack = 'timeout'
                body = ack.encode()
                self.send_response(200 if ack.endswith(':ok') else 500)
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

    receipt = {}
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    srv_thread = threading.Thread(target=server.serve_forever, daemon=True)
    srv_thread.start()
    try:
        case.wait('ready')
        assert case.wait('filesystem')['value'] == 'unavailable'
        assert case.wait('scratch')['value'] == 'verified-tmpfs'
        sandbox = json.loads(case.wait('sandbox')['value'])
        assert sandbox['route'] == 'userns' and sandbox['renderer']['seccomp'] == 2, sandbox
        if mode != 'unbound':
            case.send(f'bind {mode}')
            assert case.wait('bound')['value'] == 'ok'
        case.send(f'navigate http://127.0.0.1:{server.server_port}/enum?mode={mode}')
        loaded = case.wait('load')
        assert loaded['value'] == '200' and int(loaded['document']) > 0, loaded
        if tracer_killed:
            trace_coverage.kill_tracer(case.tracer)
        case.wait('title', lambda e: e['value'] == 'ALLOY_ENUM_DONE', timeout=90)
        reports.check()
        assert result_holder['body'] is not None, 'missing /result POST'
        receipt['page'] = json.loads(result_holder['body'].decode('utf-8'))
        processes = OwnedProcesses(case.process.pid, out)
        try:
            assert {'supervisor', 'browser', 'renderer'} <= processes.live_roles(), processes.members
            case.send('close')
            terminal = case.wait('closed')
            assert terminal['value'] == 'closed', terminal
            processes.exited()
            receipt['reaped'] = processes.members
        finally:
            processes.close()
    finally:
        case.finish()
        server.shutdown()
        server.server_close()
        srv_thread.join(timeout=10)

    receipt['trace'] = trace_coverage.check_trace(
        case.folder, 'trace', case.folder / 'stderr.log',
        case.process.pid, case.tracer, tracer_killed)
    receipt['controls'] = check_no_native(case.folder)
    log = (case.folder / 'app.log').read_text(errors='replace').splitlines()
    faults = [line for line in log if 'ALLOY_CAPTURE_FIXTURE_FAULT' in line]
    rules_ok, detail = JUDGES[mode](receipt['page'])
    receipt['rules_ok'] = rules_ok and not faults
    receipt['detail'] = detail
    receipt['faults'] = faults
    (case.folder / 'result.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print(spec, f'rules={receipt["rules_ok"]}',
          'trace', receipt['trace'].get('negative_control', 'complete'),
          f"threads={receipt['controls']['trace_threads']}", flush=True)
    return receipt['rules_ok'], receipt


def main():
    out, probe, page, root = map(Path, sys.argv[1:5])
    root.mkdir()
    page_bytes = page.read_bytes()
    modes = sys.argv[5:] or DEFAULT_MODES
    receipt = {'view': 'guest', 'cases': {}}
    ok = True
    for spec in modes:
        try:
            case_ok, detail = run_case(spec, out, probe, page_bytes, root)
            receipt['cases'][spec] = {
                'rules_ok': case_ok,
                'detail': detail['detail'],
                'trace': detail['trace'],
                'controls': detail['controls'],
                'faults': detail['faults'],
            }
            ok &= case_ok
        except Exception as error:
            ok = False
            receipt['cases'][spec] = {'error': repr(error)}
            print(spec, repr(error), flush=True)
    receipt['pass'] = ok
    (root / 'enumerate-receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print('GUEST_ENUMERATE', 'PASS' if ok else 'FAIL', flush=True)
    return 0 if ok else 1


if __name__ == '__main__':
    raise SystemExit(main())
