#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Run the Verify-only regular-view camera fixture on the m8 guest."""
import argparse
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import signal
import subprocess
import threading
import time

import trace_coverage
from capture_receipts import (CASE_MODES, CONTRACT_MODES, case_ends_ok, contract_ends_ok,
                              contract_kind, expected_reasons, unbound_receipts)


class ProbeHandler(SimpleHTTPRequestHandler):
    def __init__(self, *args, directory, **kwargs):
        super().__init__(*args, directory=directory, **kwargs)

    def do_GET(self):
        if not self.path.startswith('/m8/'):
            return super().do_GET()
        case = self.server.case
        try:
            if self.path == '/m8/pending-navigation' and case.mode == 'lifetime-cancel':
                case.navigation_started.set()
                # Hold the response beyond StopLoad(), not just until the
                # browser gets the test signal. This request never commits.
                case.finished.wait(timeout=45)
                return
            if self.path == '/m8/await-navigation' and case.mode == 'lifetime-cancel':
                if not case.navigation_started.wait(timeout=10):
                    raise RuntimeError('No pending main-frame request reached the server')
            elif self.path == '/m8/await-end' and case.mode.startswith('lifetime-'):
                case.await_ends()
            elif self.path == '/m8/await-end' and case.mode in CONTRACT_MODES + CASE_MODES:
                case.await_contract_ends()
            elif self.path == '/m8/await-restart' and case.mode == 'reconfigure-abort':
                case.await_restart()
            elif self.path == '/m8/kill-audio' and case.mode == 'lifetime-utility':
                case.kill_audio()
            elif self.path == '/m8/kill-renderer' and case.mode == 'lifetime-renderer-kill':
                case.kill_renderer()
            else:
                return self.send_error(404)
        except (OSError, RuntimeError) as error:
            print(f'{case.mode}: {error}', flush=True)
            return self.send_error(500, str(error))
        self.send_response(204)
        self.end_headers()


class Case:
    def __init__(self, mode, directory):
        self.mode = mode
        self.directory = directory
        self.navigation_started = threading.Event()
        self.finished = threading.Event()
        self.proc = None
        self.killed = False

    def rows(self, prefix):
        return [s for s in (self.directory / 'browser.log').read_text(errors='replace').splitlines()
                if s.startswith(prefix)]

    def metrics(self, kind, event):
        prefix = f'ALLOY_LIFETIME_{kind}_{event} '
        return [tuple(map(int, row[len(prefix):].split())) for row in self.rows(prefix)]

    def await_ends(self):
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline and not self.finished.is_set():
            if self.metrics('MIC', 'END') and self.metrics('CAMERA', 'END'):
                return
            self.finished.wait(0.025)
        raise RuntimeError('No two provider end receipts before page teardown')

    def await_contract_ends(self):
        # A contract case's page stopped its last track: wait until the app
        # has seen every stream of the case's kind end, so the view's close
        # can't overtake the page's stop. A waiting bound, not a speed check.
        kinds = (contract_kind(self.mode),) if self.mode in CONTRACT_MODES else ('MIC', 'CAMERA')
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline and not self.finished.is_set():
            counts = [(len(self.metrics(k, 'START')), len(self.metrics(k, 'END'))) for k in kinds]
            if any(s for s, _ in counts) and all(s == e for s, e in counts):
                return
            self.finished.wait(0.025)
        raise RuntimeError(f'Not every {kinds} stream ended before the page result')

    def await_restart(self):
        # The page's applyConstraints restarted the camera: wait until the
        # app has the new stream's start (held), so the page's stop finds it
        # pending. A waiting bound, not a speed check.
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline and not self.finished.is_set():
            if len(self.metrics('CAMERA', 'START')) == 2:
                return
            self.finished.wait(0.025)
        raise RuntimeError('No restarted camera stream reached the app')

    def kill_audio(self):
        if self.killed or not self.proc or self.proc.poll() is not None:
            raise RuntimeError('No live probe browser for utility negative control')
        # -D keeps the traced child as our direct Popen child. Chromium's
        # AudioService is a direct child of that owned browser, not a zygote.
        browser = self.proc.pid
        for path in Path('/proc').glob('[0-9]*'):
            try:
                fd = os.pidfd_open(int(path.name))
            except ProcessLookupError:
                continue
            try:
                ppid = (path / 'stat').read_text().rsplit(')', 1)[1].split()[1]
                raw_args = (path / 'cmdline').read_bytes()
                args = raw_args.rstrip(b'\0').split(b'\0')
                if len(args) == 1:
                    # Chromium may flatten argv when setting the process title.
                    args = args[0].split()
                if int(ppid) == browser and (path / 'exe').samefile(f'/proc/{browser}/exe') and \
                        b'--type=utility' in args and \
                        b'--utility-sub-type=audio.mojom.AudioService' in args:
                    signal.pidfd_send_signal(fd, signal.SIGKILL)
                    (self.directory / 'killed-audio.txt').write_text(
                        f'SIGKILL pid={path.name} ppid={browser} argv={args!r}\n')
                    self.killed = True
                    return
            except (FileNotFoundError, ProcessLookupError, PermissionError):
                pass
            finally:
                os.close(fd)
        raise RuntimeError('No AudioService child of this probe browser found')

    def kill_renderer(self):
        if self.killed or not self.proc or self.proc.poll() is not None:
            raise RuntimeError('No live probe browser for renderer kill')
        # Renderers come from the zygote, so match the browser's own session
        # (start_new_session) and executable instead of the parent.
        browser = self.proc.pid
        killed = []
        for path in Path('/proc').glob('[0-9]*'):
            try:
                fd = os.pidfd_open(int(path.name))
            except ProcessLookupError:
                continue
            try:
                session = int((path / 'stat').read_text().rsplit(')', 1)[1].split()[3])
                args = (path / 'cmdline').read_bytes().rstrip(b'\0').split(b'\0')
                if len(args) == 1:
                    args = args[0].split()
                if session == browser and (path / 'exe').samefile(f'/proc/{browser}/exe') and \
                        b'--type=renderer' in args:
                    signal.pidfd_send_signal(fd, signal.SIGKILL)
                    killed.append(f'SIGKILL pid={path.name} sid={browser} argv={args!r}')
            except (FileNotFoundError, ProcessLookupError, PermissionError):
                pass
            finally:
                os.close(fd)
        # The page's renderer and any spare renderer all belong to this probe.
        if not killed:
            raise RuntimeError('No renderer of this probe browser found')
        (self.directory / 'killed-renderer.txt').write_text('\n'.join(killed) + '\n')
        self.killed = True

    def verify_ends(self):
        if self.mode in CONTRACT_MODES:
            kind = contract_kind(self.mode)
            starts = self.metrics(kind, 'START')
            ends = self.metrics(kind, 'END')
            unbound = self.rows('ALLOY_LIFETIME_CAMERA_UNBOUND')
            print(f'{self.mode} {kind} starts={starts} ends={ends} unbound={len(unbound)}',
                  flush=True)
            # The view closes after the page's result: one more OnUnbound.
            valid = contract_ends_ok(self.mode, starts, ends) and \
                len(unbound) == unbound_receipts(self.mode)
            if kind == 'MIC':
                # The microphone cases open no camera.
                valid &= not self.metrics('CAMERA', 'START')
            if self.mode in ('unbind', 'mic-unbind'):
                valid &= self.rows('ALLOY_CAPTURE_UNBIND_VERIFY ') == \
                    ['ALLOY_CAPTURE_UNBIND_VERIFY ok']
            return valid
        if self.mode in CASE_MODES:
            valid = True
            for kind, reasons in expected_reasons(self.mode).items():
                starts = self.metrics(kind, 'START')
                ends = self.metrics(kind, 'END')
                print(f'{self.mode} {kind} starts={starts} ends={ends}', flush=True)
                valid &= case_ends_ok(reasons, starts, ends)
            return valid
        if not self.mode.startswith('lifetime-'):
            return True
        # alloy_capture_end_reason_t (camera and microphone): track=2,
        # document=3, view closed=7, device error=10.
        expect_camera = 3 if self.mode == 'lifetime-navigate' else 2
        if self.mode == 'lifetime-close':
            expect_camera = 7
        expect_mic = dict(zip(('lifetime-navigate', 'lifetime-utility'), (3, 10))).get(self.mode, 2)
        if self.mode == 'lifetime-renderer-kill':
            # Decision (e): no page reason means the document ended.
            expect_camera = expect_mic = 3
        valid = True
        for kind, reason in [('CAMERA', expect_camera), ('MIC', expect_mic)]:
            starts = self.metrics(kind, 'START')
            ends = self.metrics(kind, 'END')
            print(f'{self.mode} {kind} starts={starts} ends={ends}', flush=True)
            if kind == 'MIC' and self.mode == 'lifetime-close':
                valid &= not starts and not ends
            else:
                valid &= len(starts) == 1 and ends == [(starts[0][0], reason)]
        return valid and (self.mode not in ('lifetime-utility', 'lifetime-renderer-kill')
                          or self.killed)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('evidence', type=Path)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--trace', action='store_true')
    parser.add_argument('--modes', nargs='+', default=[
        'capture', 'unsupported-format', 'unbound', 'consent-denied',
        'mixed', 'display-unbound', 'stale',
    ])
    args = parser.parse_args()
    fixtures = Path(__file__).resolve().parents[1]
    binary = args.binary.resolve()
    root = args.evidence.resolve()
    def handler(*args, **kwargs):
        return ProbeHandler(*args, directory=fixtures, **kwargs)
    with ThreadingHTTPServer(('127.0.0.1', 0), handler) as server:
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        success = True
        try:
            for index, mode in enumerate(args.modes):
                # Indexed, so a mode can repeat within one run.
                case = root / (mode if args.modes.count(mode) == 1 else f'{index:02d}-{mode}')
                case.mkdir(parents=True)
                probe = server.case = Case(mode, case)
                url = (f'http://127.0.0.1:{server.server_port}/'
                       f'regular_camera_probe.html?mode={mode}')
                command = [str(binary), url, mode, str(case), '--disable-gpu',
                           '--disable-background-networking', '--no-sandbox']
                if args.trace:
                    command[:0] = [trace_coverage.STRACE, '-D', '-ff', '-yy', '-ttt',
                                   '-s', '512', '-e', 'trace=%file,%network,%process',
                                   '-o', str(case / 'syscalls')]
                with (case / 'browser.log').open('w') as log:
                    proc = subprocess.Popen(command, stdout=log, stderr=log,
                                            start_new_session=True)
                    probe.proc = proc
                    tracer = trace_coverage.tracer_of(proc.pid, timeout=30) if args.trace else None
                    try:
                        code = proc.wait(timeout=45)
                    except subprocess.TimeoutExpired:
                        os.killpg(proc.pid, 9)
                        proc.wait()
                        code = 124
                    finally:
                        probe.finished.set()
                (case / 'exit.txt').write_text(f'{code}\n')
                (case / 'browser.pid').write_text(f'{proc.pid}\n')
                rows = [s for s in (case / 'browser.log').read_text(errors='replace').splitlines()
                        if s.startswith('ALLOY_CAMERA_')]
                print(f'{mode} exit {code}: {rows}', flush=True)
                endings = probe.verify_ends()
                # A killed renderer can't report a page result; the browser
                # reports the termination and verifies the provider instead.
                marker = ('ALLOY_CAMERA_RENDERER_TERMINATED' if mode == 'lifetime-renderer-kill'
                          else 'ALLOY_CAMERA_RESULT PASS ')
                traced = not args.trace or trace_coverage.record_trace_check(
                    case, 'syscalls', case / 'browser.log', proc.pid, tracer)
                print(f'{mode} trace_check={traced}', flush=True)
                success &= endings and code == 0 and traced and \
                    any(s.startswith(marker) for s in rows)
        finally:
            server.shutdown()
            thread.join()
    return 0 if success else 1


if __name__ == '__main__':
    raise SystemExit(main())
