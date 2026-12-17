#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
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
from guest_test_support.capture import trace_coverage


def guest_page(template):
    template = template.replace("console.log('ALLOY_MIC_RESULT", "report('ALLOY_MIC_RESULT")
    template = template.replace("const media =", "const report = title => document.title = title;\nconst media =")
    template = template.replace("case 'mixed':", "case 'mixed-unbound':\n    case 'mixed':")
    template = template.replace("case 'capture': return capture();", """case 'capture': return capture();
    case 'stale': {
      const rejection = await denied(() => media.getUserMedia({audio:true}), ['AbortError', 'NotAllowedError']);
      return {rejection};
    }
    case 'display-no-activation': {
      check(!navigator.userActivation.isActive, 'Unexpected activation');
      return {rejection: await denied(() => media.getDisplayMedia({video:true}), ['InvalidStateError', 'NotAllowedError']), activation:false};
    }
    case 'close':
    case 'disconnect': {
      const stream = await media.getUserMedia({audio:{echoCancellation:false, noiseSuppression:false, autoGainControl:false}});
      window.activeStream = stream;
      const recorder = new MediaRecorder(stream, {mimeType:'audio/webm;codecs=opus'});
      window.activeRecorder = recorder;
      const data = new Promise(resolve => recorder.addEventListener('dataavailable', e => resolve(e.data), {once:true}));
      recorder.start(650);
      const audio = await new OfflineAudioContext(1, 1, 48000).decodeAudioData(await (await data).arrayBuffer());
      const tones = readTones(audio);
      check(tones.length >= 2 && tones.every((tone, i) => !i || tone === (tones[i - 1] % 8) + 1), `No active tones: ${tones}`);
      check(recorder.state === 'recording' && stream.getAudioTracks()[0].readyState === 'live', 'Not actively recording');
      return {tones, track:'live', recorder:'recording'};
    }""")
    ready = ("}, {once: true});\n// Ready once the page has produced frames, so the probe's click hits the button.\n"
             "addEventListener('load', () => requestAnimationFrame(() => requestAnimationFrame(\n"
             "    () => console.log('ALLOY_MIC_READY'))), {once: true});")
    header = "document.querySelector('button').addEventListener('click', async () => {"
    # The page's own text must still be there: a silent no-op would leave the
    # guest page waiting for a click.
    assert template.count(ready) == 1 and template.count(header) == 1, 'regular page changed'
    return template.replace(header, "async function probe() {").replace(
        ready,
        "}\nif (mode === 'display') { document.querySelector('button').addEventListener('click', probe, {once:true}); addEventListener('load', () => report('ALLOY_MIC_READY'), {once:true}); } else { addEventListener('load', probe, {once:true}); }")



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
                 '-e', 'trace=%file,%network,%process,write,writev,memfd_create,mmap,munmap,close',
                 '-o', str(folder/'trace')]
        self.stdout = (folder/'app.log').open('x')
        self.stderr = (folder/'stderr.log').open('x')
        self.process = subprocess.Popen(trace + [str(probe), '--ozone-platform=headless',
                '--use-gl=angle', '--use-angle=swiftshader', '--disable-background-networking'],
                cwd=out, env=self.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=self.stderr, text=True, bufsize=1)
        # Note (8): the tracer, to prove it stayed attached to the end.
        self.tracer = trace_coverage.tracer_of(self.process.pid, timeout=30)
        self.thread = threading.Thread(target=self.read, daemon=True)
        self.thread.start()

    def read(self):
        for line in self.process.stdout:
            self.stdout.write(line)
            self.stdout.flush()
            if line.startswith('MIC_EVENT '):
                self.queue.put(parse_event(line, 'MIC_EVENT '))
        self.queue.put(None)

    def send(self, command):
        self.process.stdin.write(command + '\n')
        self.process.stdin.flush()

    def wait(self, event, predicate=lambda e: True, timeout=30, start=0):
        deadline = time.monotonic() + timeout
        while True:
            for row in self.events[start:]:
                assert row['event'] != 'error', row
                assert row['event'] != 'garbled', ('garbled output line', row['value'])
                if row['event'] == event and predicate(row):
                    return row
            left = deadline - time.monotonic()
            assert left > 0, (self.folder, event, self.events)
            try:
                row = self.queue.get(timeout=min(left, 1))
            except queue.Empty:
                continue
            assert row is not None, (self.folder, event, self.process.poll())
            self.events.append(row)

    def trace_rows(self, text):
        return [(p.name, row) for p in self.folder.glob('trace.*')
                for row in p.read_text(errors='replace').splitlines() if text in row]

    def await_trace(self, text, predicate):
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            rows = [row for row in self.trace_rows(text) if predicate(*row)]
            if rows:
                return rows
            time.sleep(.08)
        raise AssertionError((text, self.trace_rows(text)))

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
    traces = sorted(folder.glob('trace.*'))
    assert traces
    coverage = []
    for path in traces:
        data = path.read_text(errors='replace')
        hits = [row for row in data.splitlines() if device.search(row) or native.search(row)]
        assert not hits, (path, hits[:5])
        if 'execve(' in data:
            coverage += [(path.name, row) for row in data.splitlines() if 'execve(' in row]
    assert any('alloy_guest_host' in row for _, row in coverage), coverage
    assert any('alloy_guest_engine' in row for _, row in coverage), coverage
    return {'trace_threads':len(traces), 'native_device_or_service_accesses':0, 'execs':coverage}


def check_ring_retired(case, processes):
    ring = case.trace_rows('alloy-microphone')
    creators = [name for name, row in ring if 'memfd_create("alloy-microphone"' in row]
    assert len(creators) == 1, ring
    maps = [(name, match) for name, row in ring if (match := re.search(
        r'mmap\([^,]+, (\d+), PROT_READ\|PROT_WRITE, MAP_SHARED, .* = (0x[0-9a-f]+)$', row))]
    assert len(maps) == 1 and maps[0][0] == creators[0], maps
    size, start = maps[0][1].groups()
    retired = case.trace_rows(f'munmap({start}, {size})')
    assert any(row.endswith('= 0') and not any(name == f'trace.{p["pid"]}' for p in processes)
               for name, row in retired), (ring, retired)
    assert any('mmap(' in row and 'PROT_READ, MAP_SHARED' in row for _, row in ring), ring
    return {'ring':ring, 'app_unmap':retired}


def run_case(mode, out, probe, root, url):
    case = Case(out, probe, root/mode)
    receipt = {}
    try:
        case.wait('ready')
        assert case.wait('filesystem')['value'] == 'unavailable'
        assert case.wait('scratch')['value'] == 'verified-tmpfs'
        sandbox = json.loads(case.wait('sandbox')['value'])
        assert sandbox['route'] == 'userns' and sandbox['renderer']['seccomp'] == 2, sandbox
        if mode in ('capture', 'consent-denied', 'mixed', 'stale', 'close', 'disconnect'):
            case.send('bind ' + ('deny' if mode == 'consent-denied' else 'allow'))
            assert case.wait('bound')['value'] == 'ok'
        if mode == 'display':
            case.send('stream')
            case.wait('configured')
        if mode == 'stale':
            case.send('hold')
            case.wait('hold')
        case.send('navigate ' + url + '?mode=' + mode)
        loaded = case.wait('load')
        assert loaded['value'] == '200' and int(loaded['document']) > 0, loaded
        if mode == 'display':
            case.wait('title', lambda e: e['value'] == 'ALLOY_MIC_READY')
            frame = case.wait('frame', lambda e: e['document'] == loaded['document'])
            case.send(f"click {frame['document']} {frame['value']}")
        if mode == 'stale':
            # v3: the guest asks the app with device-request.
            consent = case.await_trace('device-request', lambda _, row:
                                       'sendmsg(' in row or 'sendto(' in row)
            following = len(case.events)
            case.send('navigate ' + url + '?mode=replacement')
            replacement = case.wait('load', start=following)
            assert replacement['value'] == '200' and int(replacement['document']) > int(loaded['document'])
            case.wait('title', lambda e: e['document'] == replacement['document'] and e['value'] == 'REPLACEMENT')
            stop = case.await_trace('device-request-ended', lambda _, row:
                                    'sendmsg(' in row or 'sendto(' in row)
            case.send('release')
            case.wait('release')
            # The app side now drops an answer to an ended request before
            # sending it; any late answer that is sent is refused by the
            # guest. Either way no stream may start (checked below).
            reply = [row for row in case.trace_rows('device-consent')
                     if 'sendmsg(' in row[1] or 'sendto(' in row[1]]
            receipt.update(original=loaded, replacement=replacement, consent=consent, retired=stop, late_reply=reply)
        else:
            row = case.wait('title', lambda e: e['value'].startswith('ALLOY_MIC_RESULT '))
            assert row['document'] == loaded['document'], row
            assert row['value'].startswith('ALLOY_MIC_RESULT PASS '), row
            receipt['page'] = json.loads(row['value'].removeprefix('ALLOY_MIC_RESULT PASS '))
        processes = OwnedProcesses(case.process.pid, out)
        try:
            assert {'supervisor','browser','renderer'} <= processes.live_roles(), processes.members
            if mode == 'disconnect':
                receipt['killed'] = processes.kill('browser')
            else:
                case.send('close')
            terminal = case.wait('closed')
            assert terminal['value'] == ('failed' if mode == 'disconnect' else 'closed'), terminal
            assert any(e['event'] == 'view-closed' for e in case.events), case.events
            processes.exited()
            receipt.update(terminal=terminal, reaped=processes.members)
        finally:
            processes.close()
    finally:
        case.finish()
    receipt['trace'] = trace_coverage.check_trace(case.folder, 'trace', case.folder/'stderr.log',
                                                  case.process.pid, case.tracer)
    app_log = (case.folder/'app.log').read_text(errors='replace')
    assert 'ALLOY_CAPTURE_FIXTURE_FAULT' not in app_log, app_log
    if mode == 'stale':
        assert not case.trace_rows('microphone-start'), 'Stale consent started a stream'
        # The provider answered the held request after it ended; Alloy refused.
        assert re.search(r'^ALLOY_LATE_ANSWER \d+ refused$', app_log, re.M), app_log
    if mode in ('close', 'disconnect'):
        receipt.update(check_ring_retired(case, receipt['reaped']))
    receipt['controls'] = check_no_native(case.folder)
    assert all((case.folder/f"trace.{row['pid']}").is_file() for row in receipt['reaped']), receipt['reaped']
    (case.folder/'result.json').write_text(json.dumps(receipt, indent=2)+'\n')
    print(mode, receipt.get('page', 'late approval refused'), receipt['terminal']['value'],
          f"trace threads={receipt['controls']['trace_threads']}", flush=True)


class Page(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = (b'<!doctype html><title>REPLACEMENT</title>' if self.path.endswith('mode=replacement')
                else self.server.page)
        self.send_response(200)
        self.send_header('Content-Type', 'text/html; charset=utf-8')
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        self.wfile.write(body)


def main():
    out, probe, template, root = map(Path, sys.argv[1:5])
    root.mkdir()
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Page)
    server.page = guest_page(template.read_text()).encode()
    (root/'page.html').write_bytes(server.page)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    mode_list = sys.argv[5:] or ('capture', 'unbound', 'consent-denied', 'stale', 'camera',
                                 'display-no-activation', 'display', 'mixed-unbound', 'mixed', 'close', 'disconnect')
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
    print(f'GUEST_MICROPHONE_PASS {len(mode_list)}', flush=True)


if __name__ == '__main__':
    main()
