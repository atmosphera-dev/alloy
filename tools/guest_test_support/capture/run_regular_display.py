#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Run the Verify-only regular-view display fixture on the m8 guest.

Each mode runs one probe browser; the page drives the numbered display
provider and the provider prints its receipts (request, start, refresh, end
with reason, unbound), which are checked here per mode.
"""
import argparse
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import subprocess
import threading

import trace_coverage

# CaptureEndReason values.
# alloy_capture_end_reason_t (public) values.
TRACK_STOPPED, DOCUMENT_ENDED, REVOKED, VIEW_CLOSED, START_FAILED = 2, 3, 4, 7, 9
EXPECTED_END = {
    'capture': TRACK_STOPPED, 'constraints': TRACK_STOPPED,
    'app-end': REVOKED, 'close': VIEW_CLOSED,
    'navigate': DOCUMENT_ENDED, 'start-busy': START_FAILED,
}
NO_STREAM = ('no-activation', 'unbound', 'consent-denied')


def receipts(log, prefix):
    return [row[len(prefix):].split() for row in log if row.startswith(prefix)]


def verify(mode, log):
    faults = [row for row in log if 'ALLOY_CAPTURE_FIXTURE_FAULT' in row]
    if faults:
        print(f'{mode} fixture faults={faults}', flush=True)
        return False
    starts = receipts(log, 'ALLOY_DISPLAY_START ')
    ends = receipts(log, 'ALLOY_DISPLAY_END ')
    requests = receipts(log, 'ALLOY_DISPLAY_REQUEST ')
    print(f'{mode} requests={requests} starts={starts} ends={ends}', flush=True)
    if mode in NO_STREAM:
        return not starts and not ends and (mode != 'no-activation' or not requests)
    if mode == 'audio-start-busy':
        # Clarification 5: the audio start failed; both streams end
        # START_FAILED, each once.
        audio = receipts(log, 'ALLOY_DISPLAY_AUDIO_START ')
        print(f'{mode} audio_starts={audio}', flush=True)
        return len(requests) == 1 and len(starts) == 1 and len(audio) == 1 and \
            sorted(ends) == sorted([[starts[0][0], str(START_FAILED)],
                                    [audio[0][0], str(START_FAILED)]])
    if mode == 'audio':
        audio = receipts(log, 'ALLOY_DISPLAY_AUDIO_START ')
        print(f'{mode} audio_starts={audio}', flush=True)
        return len(requests) == 1 and len(starts) == 1 and len(audio) == 1 and \
            sorted(ends) == sorted([[starts[0][0], str(TRACK_STOPPED)],
                                    [audio[0][0], str(TRACK_STOPPED)]])
    valid = len(requests) == 1 and len(starts) == 1 and \
        ends == [[starts[0][0], str(EXPECTED_END[mode])]]
    if mode in ('capture', 'constraints'):
        valid &= bool(receipts(log, 'ALLOY_DISPLAY_REFRESH '))
    if mode == 'close':
        valid &= log.index(next(r for r in log if r.startswith('ALLOY_DISPLAY_END '))) < \
            log.index('ALLOY_DISPLAY_UNBOUND')
    return valid


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('evidence', type=Path)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--trace', action='store_true')
    parser.add_argument('--modes', nargs='+', default=[
        'capture', 'constraints', 'audio', 'app-end', 'close', 'navigate', 'start-busy',
        'audio-start-busy',
        'consent-denied', 'unbound', 'no-activation', 'capture+tracer-killed'])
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
            for index, spec in enumerate(args.modes):
                # '<mode>+tracer-killed': the Note (8) negative control.
                mode, tracer_killed = trace_coverage.split_mode(spec)
                case = root / (spec if args.modes.count(spec) == 1 else f'{index:02d}-{spec}')
                case.mkdir(parents=True)
                url = (f'http://127.0.0.1:{server.server_port}/'
                       f'regular_display_probe.html?mode={mode}')
                command = [str(binary), url, mode, str(case), '--disable-gpu',
                           '--disable-background-networking', '--no-sandbox']
                if args.trace:
                    command[:0] = [trace_coverage.STRACE, '-D', '-ff', '-yy', '-ttt', '-s', '512',
                                   '-e', 'trace=%file,%network,%process,%ipc',
                                   '-o', str(case / 'syscalls')]
                with (case / 'browser.log').open('w') as out:
                    proc = subprocess.Popen(command, stdout=out, stderr=out,
                                            start_new_session=True)
                    tracer = trace_coverage.tracer_of(proc.pid, timeout=30) if args.trace else None
                    try:
                        if tracer_killed:
                            trace_coverage.kill_tracer_on_row(case / 'browser.log',
                                                              'ALLOY_DISPLAY_START ', proc, tracer)
                        code = proc.wait(timeout=60)
                    except subprocess.TimeoutExpired:
                        os.killpg(proc.pid, 9)
                        proc.wait()
                        code = 124
                (case / 'exit.txt').write_text(f'{code}\n')
                log = (case / 'browser.log').read_text(errors='replace').splitlines()
                pages = [r for r in log if r.startswith('ALLOY_DISPLAY_RESULT')]
                print(f'{mode} exit {code}: {pages}', flush=True)
                passed = mode == 'close' or any(r.startswith('ALLOY_DISPLAY_RESULT PASS ')
                                                 for r in pages)
                traced = not args.trace or trace_coverage.record_trace_check(
                    case, 'syscalls', case / 'browser.log', proc.pid, tracer, tracer_killed)
                print(f'{spec} trace_check={traced}', flush=True)
                success &= code == 0 and passed and verify(mode, log) and traced
        finally:
            server.shutdown()
            thread.join()
    return 0 if success else 1


if __name__ == '__main__':
    raise SystemExit(main())
