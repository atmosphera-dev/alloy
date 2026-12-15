#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Phase 2C WebRTC loopback peer proof in guest views (plan 3.4).

Runs 'av' (microphone + camera), 'display' (display video) and the Note (8)
negative control 'av+tracer-killed' under strace, checking peer_rules.py,
complete trace coverage, and zero native device/audio/portal/screen access.
Usage: run_guest_peer.py <out> <probe> <page> <evidence> [modes...]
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

from guest_test_support.display import environment
from guest_test_support.session import OwnedProcesses
import peer_rules
import trace_coverage

DEFAULT_MODES = ['ungranted', 'revoke', 'av', 'display', 'av+tracer-killed']

JUDGES = {
    'av': peer_rules.judge_av,
    'display': peer_rules.judge_display,
    'ungranted': peer_rules.judge_ungranted,
    'revoke': peer_rules.judge_revoke,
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
            if line.startswith('PEER_EVENT '):
                self.queue.put(parse_event(line, 'PEER_EVENT '))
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
    mdns = re.compile(r'224\.0\.0\.251|ff02::fb|htons\(5353\)')
    traces = sorted(folder.glob('trace.*'))
    assert traces
    coverage = []
    for path in traces:
        data = path.read_text(errors='replace')
        hits = [row for row in data.splitlines()
                if device.search(row) or native.search(row) or screen.search(row) or mdns.search(row)]
        assert not hits, (path, hits[:5])
        coverage += [(path.name, row) for row in data.splitlines() if 'execve(' in row]
    assert any('alloy_guest_host' in row for _, row in coverage), coverage
    assert any('alloy_guest_engine' in row for _, row in coverage), coverage
    return {'trace_threads': len(traces), 'native_device_service_or_screen_accesses': 0}


def run_case(spec, out, probe, root, port):
    mode, tracer_killed = trace_coverage.split_mode(spec)
    case = Case(out, probe, root / spec)
    receipt = {}
    try:
        case.wait('ready')
        assert case.wait('filesystem')['value'] == 'unavailable'
        assert case.wait('scratch')['value'] == 'verified-tmpfs'
        sandbox = json.loads(case.wait('sandbox')['value'])
        assert sandbox['route'] == 'userns' and sandbox['renderer']['seccomp'] == 2, sandbox
        case.send(f'bind {mode}')
        assert case.wait('bound')['value'] == 'ok'
        if mode == 'display':
            case.send('stream')
            case.wait('configured')
        case.send(f'navigate http://127.0.0.1:{port}/peer?mode={mode}')
        loaded = case.wait('load')
        assert loaded['value'] == '200' and int(loaded['document']) > 0, loaded
        if tracer_killed:
            trace_coverage.kill_tracer(case.tracer)
        if mode == 'display':
            case.wait('title', lambda e: e['value'] == 'ALLOY_PEER_READY')
            frame = case.wait('frame', lambda e: e['document'] == loaded['document'])
            case.send(f"click {frame['document']} {frame['value']}")
        row = case.wait('title', lambda e: e['value'].startswith('ALLOY_PEER_RESULT '), timeout=90)
        receipt['page'] = json.loads(row['value'].removeprefix('ALLOY_PEER_RESULT '))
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
    modes = sys.argv[5:] or DEFAULT_MODES
    receipt = {'view': 'guest', 'cases': {}}
    ok = True
    try:
        for spec in modes:
            try:
                case_ok, detail = run_case(spec, out, probe, root, server.server_port)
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
    finally:
        server.shutdown()
        server.server_close()
        thread.join()
    receipt['pass'] = ok
    (root / 'peer-receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print('GUEST_PEER', 'PASS' if ok else 'FAIL', flush=True)
    return 0 if ok else 1


if __name__ == '__main__':
    raise SystemExit(main())
