#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Run the guest-view numbered display proof (Verify fixture) with strace."""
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
import trace_coverage

FIXTURES = Path(__file__).resolve().parents[1]
# CaptureEndReason values, as printed by the Verify fixture.
# alloy_capture_end_reason_t (public) values.
TRACK_STOPPED, REVOKED, VIEW_CLOSED, DISCONNECTED, START_FAILED = 2, 4, 7, 8, 9
# A closed view ends VIEW_CLOSED; a killed guest browser DISCONNECTED.
# 'constraints': applyConstraints keeps the one stream (no restart, no new
# request) until the page stops it (Note (4)).
EXPECTED_END = {'capture': TRACK_STOPPED, 'constraints': TRACK_STOPPED, 'app-end': REVOKED, 'close': VIEW_CLOSED,
                'disconnect': DISCONNECTED, 'start-busy': START_FAILED}



def parse_event(line, prefix):
    """One probe event line; a line that isn't whole JSON (e.g. output from
    two threads interleaved) becomes a 'garbled' event that fails the case,
    instead of silently ending the reader thread."""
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
                 '-o', str(folder/'trace')]
        self.stdout = (folder/'app.log').open('x')
        self.stderr = (folder/'stderr.log').open('x')
        self.process = subprocess.Popen(trace + [str(probe), '--ozone-platform=headless',
                '--use-gl=angle', '--use-angle=swiftshader', '--disable-background-networking'],
                cwd=out, env=self.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=self.stderr, text=True, bufsize=1)
        # Note (8): the tracer, to prove it stayed attached to the end.
        self.tracer = trace_coverage.tracer_of(self.process.pid, timeout=30)
        self.lines = []
        self.thread = threading.Thread(target=self.read, daemon=True)
        self.thread.start()

    def read(self):
        for line in self.process.stdout:
            self.stdout.write(line)
            self.stdout.flush()
            self.lines.append(line.rstrip('\n'))
            if line.startswith('CAPTURE_EVENT '):
                self.queue.put(parse_event(line, 'CAPTURE_EVENT '))
        self.queue.put(None)

    def send(self, command):
        self.process.stdin.write(command + '\n')
        self.process.stdin.flush()

    def wait(self, event, predicate=lambda e: True, timeout=30, start=0):
        deadline = time.monotonic() + timeout
        while True:
            for item in self.events[start:]:
                assert item['event'] != 'garbled', ('garbled output line', item['value'])
                if item['event'] == event and predicate(item):
                    return item
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise AssertionError(('timeout', event, self.events[-8:]))
            try:
                item = self.queue.get(timeout=remaining)
            except queue.Empty:
                continue
            if item is None:
                raise AssertionError(('probe exited', event, self.events[-8:]))
            if item['event'] == 'error':
                raise AssertionError(('probe error', item, self.events[-8:]))
            self.events.append(item)

    def wait_rows(self, prefix, count, timeout=30):
        """Wait for |count| printed fixture rows (the fixture prints them in
        its own order); a timeout is a failure, not a speed check."""
        deadline = time.monotonic() + timeout
        while len(self.rows(prefix)) < count:
            assert time.monotonic() < deadline, ('timeout', prefix, self.rows(prefix))
            time.sleep(0.05)
        return self.rows(prefix)

    def rows(self, prefix):
        return [tuple(map(int, l[len(prefix):].split())) for l in self.lines
                if l.startswith(prefix)]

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
    # Screen capture would need a display server connection (X11 or Wayland
    # socket) or MIT-SHM segments; an app-backed display needs neither.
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


def app_threads(folder, pid):
    """The trace files of the app process: its main thread and every thread
    it created (clone with CLONE_THREAD), e.g. the capture binding's runner."""
    threads, pending = set(), [pid]
    while pending:
        tid = pending.pop()
        name = f'trace.{tid}'
        if name in threads:
            continue
        threads.add(name)
        path = folder / name
        if path.is_file():
            pending += [int(m.group(1)) for m in re.finditer(
                r'clone3?\(.*CLONE_THREAD.*\) = (\d+)', path.read_text(errors='replace'))]
    return threads


def check_frame_slots(case):
    """App creates sealed slots; only the app maps them writable."""
    app = app_threads(case.folder, case.process.pid)
    created = [(n, r) for n, r in trace_rows(case.folder, 'memfd_create("alloy-capture-frame"')]
    writable = [(n, r) for n, r in trace_rows(case.folder, 'memfd:alloy-capture-frame')
                if 'mmap(' in r and 'PROT_WRITE' in r]
    readonly = [(n, r) for n, r in trace_rows(case.folder, 'memfd:alloy-capture-frame')
                if 'mmap(' in r and 'PROT_READ, MAP_SHARED' in r]
    assert created and all(n in app for n, _ in created), created[:3]
    assert all(n in app for n, _ in writable), writable[:3]
    assert any(n not in app for n, _ in readonly), readonly[:3]
    return {'slots_created': len(created), 'guest_readonly_maps': len(readonly)}


def check_audio_ring(case):
    """The app creates the sealed PCM ring; the guest maps it read-only."""
    app = app_threads(case.folder, case.process.pid)
    created = trace_rows(case.folder, 'memfd_create("alloy-microphone"')
    readonly = [(n, r) for n, r in trace_rows(case.folder, 'memfd:alloy-microphone')
                if 'mmap(' in r and 'PROT_READ, MAP_SHARED' in r]
    writable = [(n, r) for n, r in trace_rows(case.folder, 'memfd:alloy-microphone')
                if 'mmap(' in r and 'PROT_WRITE' in r]
    assert len(created) == 1 and created[0][0] in app, created[:3]
    assert all(n in app for n, _ in writable), writable[:3]
    assert any(n not in app for n, _ in readonly), readonly[:3]
    return {'rings_created': len(created), 'guest_readonly_maps': len(readonly)}


def trace_rows(folder, text):
    return [(p.name, row) for p in folder.glob('trace.*')
            for row in p.read_text(errors='replace').splitlines() if text in row]


def run_case(spec, out, probe, root, url):
    # '<mode>+tracer-killed' is the Note (8) negative control: the same case,
    # with the tracer killed once the page has loaded; the trace check must fail.
    mode, tracer_killed = trace_coverage.split_mode(spec)
    case = Case(out, probe, root/spec)
    receipt = {}
    try:
        case.wait('ready')
        assert case.wait('filesystem')['value'] == 'unavailable'
        assert case.wait('scratch')['value'] == 'verified-tmpfs'
        sandbox = json.loads(case.wait('sandbox')['value'])
        assert sandbox['route'] == 'userns' and sandbox['renderer']['seccomp'] == 2, sandbox
        if mode != 'unbound':
            case.send('bind ' + mode)
            assert case.wait('bound')['value'] == 'ok'
        case.send('stream')
        case.wait('configured')
        case.send(f'navigate {url}guest_display_probe.html?mode={mode}')
        loaded = case.wait('load')
        assert loaded['value'] == '200' and int(loaded['document']) > 0, loaded
        if tracer_killed:
            trace_coverage.kill_tracer(case.tracer)
        # The page proved the activation requirement; now a trusted click.
        case.wait('title', lambda e: e['value'] == 'ALLOY_DISPLAY_READY')
        frame = case.wait('frame', lambda e: e['document'] == loaded['document'])
        case.send(f"click {frame['document']} {frame['value']}")
        row = case.wait('title', lambda e: e['value'].startswith('ALLOY_DISPLAY_RESULT '))
        assert row['value'].startswith('ALLOY_DISPLAY_RESULT PASS '), row
        receipt['page'] = json.loads(row['value'].removeprefix('ALLOY_DISPLAY_RESULT PASS '))
        if mode in ('capture', 'constraints', 'consent-denied', 'start-busy', 'app-end',
                    'audio', 'audio-start-busy'):
            assert case.wait('verify')['value'] == 'ok'
        if mode == 'audio':
            # The page stopped both tracks; each ends on its own, before close.
            case.wait_rows('ALLOY_DISPLAY_END ', 2)
        processes = OwnedProcesses(case.process.pid, out)
        try:
            assert {'supervisor', 'browser', 'renderer'} <= processes.live_roles(), processes.members
            if mode == 'disconnect':
                receipt['killed'] = processes.kill('browser')
            else:
                case.send('close')
            terminal = case.wait('closed')
            assert terminal['value'] == ('failed' if mode == 'disconnect' else 'closed'), terminal
            processes.exited()
            receipt.update(terminal=terminal, reaped=processes.members)
        finally:
            processes.close()
    finally:
        case.finish()
    receipt['trace'] = trace_coverage.check_trace(case.folder, 'trace', case.folder/'stderr.log',
                                                  case.process.pid, case.tracer, tracer_killed)
    starts = case.rows('ALLOY_DISPLAY_START ')
    ends = case.rows('ALLOY_DISPLAY_END ')
    receipt.update(starts=starts, ends=ends,
                   refreshes=len(case.rows('ALLOY_DISPLAY_REFRESH ')),
                   unbound=sum(l == 'ALLOY_DISPLAY_UNBOUND' for l in case.lines))
    if mode == 'audio':
        audio = case.rows('ALLOY_DISPLAY_AUDIO_START ')
        receipt['audio_starts'] = audio
        assert len(starts) == 1 and len(audio) == 1, (starts, audio)
        assert sorted(ends) == sorted([(starts[0][0], TRACK_STOPPED),
                                       (audio[0][0], TRACK_STOPPED)]), ends
        page = receipt['page']
        assert page['numbers'] == list(range(1, 11)) and page['rate'] == 48000, page
        receipt.update(check_audio_ring(case))
    elif mode == 'audio-start-busy':
        # Clarification 5: the audio start failed; both streams end
        # START_FAILED, each once.
        audio = case.rows('ALLOY_DISPLAY_AUDIO_START ')
        receipt['audio_starts'] = audio
        assert len(starts) == 1 and len(audio) == 1, (starts, audio)
        assert sorted(ends) == sorted([(starts[0][0], START_FAILED),
                                       (audio[0][0], START_FAILED)]), ends
    elif mode in EXPECTED_END:
        assert len(starts) == 1 and ends == [(starts[0][0], EXPECTED_END[mode])], (starts, ends)
        # The control's capture ran untraced: no slot rows to check.
        if mode != 'start-busy' and not tracer_killed:
            receipt.update(check_frame_slots(case))
        if mode in ('capture', 'constraints'):
            assert receipt['refreshes'] >= 1, receipt
        if mode == 'constraints':
            requests = case.rows('ALLOY_DISPLAY_REQUEST ')
            assert len(requests) == 1 and receipt['page']['constrained'] == 240, (
                requests, receipt['page'])
    else:
        assert not starts and not ends, (starts, ends)
    if mode != 'unbound':
        assert receipt['unbound'] == 1, receipt['unbound']
    receipt['controls'] = check_no_native(case.folder)
    (case.folder/'result.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print(spec, receipt['page'], receipt['terminal']['value'], 'ends', ends,
          f"trace threads={receipt['controls']['trace_threads']}",
          'trace', receipt['trace'].get('negative_control', 'complete'), flush=True)


class Page(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        name = self.path.split('?')[0].lstrip('/')
        if name != 'guest_display_probe.html':
            self.send_error(404)
            return
        body = (FIXTURES/name).read_bytes()
        self.send_response(200)
        self.send_header('Content-Type', 'text/javascript' if name.endswith('.mjs')
                         else 'text/html; charset=utf-8')
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        self.wfile.write(body)


def main():
    out, probe, root = map(Path, sys.argv[1:4])
    root.mkdir()
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Page)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    mode_list = sys.argv[4:] or ('capture', 'constraints', 'audio', 'app-end', 'start-busy',
                                 'audio-start-busy', 'unbound',
                                 'consent-denied', 'close', 'disconnect', 'capture+tracer-killed')
    errors = []
    try:
        for mode in mode_list:
            try:
                run_case(mode, out, probe, root, f'http://127.0.0.1:{server.server_port}/')
            except Exception as error:
                errors.append(mode)
                print(mode, repr(error), flush=True)
    finally:
        server.shutdown()
        server.server_close()
        thread.join()
    assert not errors, errors
    print(f'GUEST_DISPLAY_PASS {len(mode_list)}', flush=True)


if __name__ == '__main__':
    main()
