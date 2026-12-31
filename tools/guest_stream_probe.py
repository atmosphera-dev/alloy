#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Observe CPU stream/lease and native interaction results through the SDK."""
import argparse
from contextlib import contextmanager
from functools import partial
import http.server
import json
import os
from pathlib import Path
import select
import signal
import subprocess
import threading
import time
import struct
import zlib

from guest_test_support.display import environment
from guest_test_support.session import OwnedProcesses
from workspace import validate_output, workspace_path

REPO = Path(__file__).resolve().parents[1]
WORK = workspace_path(REPO)
FIXTURES = Path(__file__).resolve().parent / 'testdata/guest-stream'
GPU_STREAM_CHECKS = ('recovery-overlap', 'held-touch-picture-kind')
STREAM_PASS = 'GUEST_STREAM_PASS'


class QuietHandler(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        path = self.path.split('?', 1)[0]
        if path == '/cursor.png':
            def chunk(kind, data):
                return struct.pack('!I', len(data)) + kind + data + struct.pack('!I', zlib.crc32(kind + data))
            pixels = (b'\0' + bytes((240, 30, 80, 255)) * 16) * 16
            body = (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('!IIBBBBB', 16, 16, 8, 6, 0, 0, 0)) +
                    chunk(b'IDAT', zlib.compress(pixels)) + chunk(b'IEND', b''))
            self.send_response(200)
            self.send_header('Content-Type', 'image/png')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if path == '/clicked':
            with self.server.click_lock:
                self.server.clicks += 1
            self.send_response(204)
            self.end_headers()
            return
        if path == '/pressed':
            self.server.native_press.set()
            self.send_response(204)
            self.end_headers()
            return
        if path == '/held.css':
            self.server.style_waiting.set()
            assert self.server.style_release.wait(120), 'held style sheet was not released'
            body = b'html{background:rgb(20,60,100)}'
            self.send_response(200)
            self.send_header('Content-Type', 'text/css')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if path == '/no-content':
            self.send_response(204)
            self.end_headers()
            return
        if path == '/custody-worker.js':
            body = b'postMessage("ready");setInterval(()=>{},1000);'
            content_type = 'application/javascript'
        elif path in ('/custody-a.html', '/custody-b.html'):
            if path == '/custody-b.html':
                self.server.cross_site_waiting.set()
                assert self.server.cross_site_release.wait(120), 'cross-site navigation not released'
            label = 'A' if path == '/custody-a.html' else 'B'
            color = '180,35,65' if label == 'A' else '25,90,170'
            body = ('''<!doctype html><style>html{background:rgb(''' + color + ''')}</style><script>
const worker=new Worker('/custody-worker.js');
worker.onmessage=()=>{document.title='CUSTODY_''' + label + '''';
fetch('/custody-executed-''' + label + '''');};
</script>''').encode()
            content_type = 'text/html'
        elif path in ('/custody-executed-A', '/custody-executed-B'):
            getattr(self.server, 'cross_site_executed_' + path[-1]).set()
            body, content_type = b'ok', 'text/plain'
        else:
            body = None
        if body is not None:
            self.send_response(200)
            self.send_header('Content-Type', content_type)
            self.send_header('Content-Length', str(len(body)))
            self.send_header('Cache-Control', 'no-store')
            self.end_headers()
            self.wfile.write(body)
            return
        if path == '/pending-input.html':
            self.server.navigation_waiting.set()
            assert self.server.navigation_release.wait(60), 'pending navigation fixture was not released'
            self.path = '/input.html'
        super().do_GET()


class Client:
    def __init__(self, out, evidence, arguments=()):
        env = environment(evidence / 'runtime', out)
        assert 'DISPLAY' not in env and 'WAYLAND_DISPLAY' not in env
        self.log = (evidence / 'consumer.log').open('xb')
        self.process = subprocess.Popen([str(out / 'alloy_guest_stream_consumer'), *arguments],
            cwd=out, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT)
        self.buffer = b''
        self.events = []

    def send(self, text):
        self.process.stdin.write((text + '\n').encode())
        self.process.stdin.flush()

    def pump(self, timeout):
        if not select.select([self.process.stdout], [], [], timeout)[0]:
            return
        data = os.read(self.process.stdout.fileno(), 65536)
        assert data, f'consumer exited {self.process.poll()}'
        self.log.write(data)
        self.log.flush()
        self.buffer += data
        while b'\n' in self.buffer:
            line, self.buffer = self.buffer.split(b'\n', 1)
            if line.startswith(b'GUEST_STREAM_EVENT '):
                event = json.loads(line[len(b'GUEST_STREAM_EVENT '):])
                assert event['event'] not in ('unavailable', 'invalid-command'), event
                self.events.append(event)

    def wait(self, event, predicate=lambda _: True, after=0, timeout=60):
        deadline = time.monotonic() + timeout
        while True:
            for value in self.events[after:]:
                if value['event'] == event and predicate(value):
                    return value
            remaining = deadline - time.monotonic()
            assert remaining > 0, f'timed out waiting for {event}: {self.events[-12:]}'
            self.pump(min(remaining, 1))

    def command(self, text, event, predicate=lambda _: True):
        after = len(self.events)
        self.send(text)
        return self.wait(event, predicate, after=after)

    def titles(self, count, after):
        deadline = time.monotonic() + 30
        while len([v for v in self.events[after:]
                   if v['event'] == 'title' and v['title'].startswith(('FRAME_', 'DAMAGE_'))]) < count:
            assert time.monotonic() < deadline, 'page/source stopped while leases were held'
            self.pump(1)

    def held(self):
        after = len(self.events)
        result = self.command('held', 'held-complete')
        rows = [v for v in self.events[after:] if v['event'] == 'held-frame']
        assert len(rows) == result['references'], (rows, result)
        assert all(v['expected'] and v['actual'] == v['expected'] for v in rows), rows
        return rows

    def retained(self, references):
        deadline = time.monotonic() + 30
        while True:
            rows = self.held()
            if len(rows) == references:
                return rows
            assert len(rows) < references and time.monotonic() < deadline, rows
            self.pump(0.05)

    def numbered_frames(self, count):
        deadline = time.monotonic() + 30
        while True:
            unique = {v['source_frame'] for v in self.events
                      if v['event'] == 'frame' and v['document'] and v['pattern']}
            if len(unique) >= count:
                return unique
            assert time.monotonic() < deadline, unique
            self.pump(0.05)

    def finish(self):
        self.send('quit')
        self.wait('finished')
        assert self.process.wait(timeout=30) == 0

    def dispose(self):
        if self.process.poll() is None:
            try:
                self.send('quit')
                self.process.wait(timeout=30)
            except (OSError, subprocess.TimeoutExpired):
                self.process.kill()
                self.process.wait(timeout=30)
        self.log.close()


def frames(out, evidence, base):
    client = Client(out, evidence)
    processes = None
    try:
        assert client.wait('prepared')['stream'] is True
        client.wait('configured', lambda v: v['width'] == 128 and v['height'] == 96)
        client.command('navigate ' + base + '/frames.html', 'navigate-queued', lambda v: v['ok'])
        client.wait('load', lambda v: v['status'] == 200)
        first = client.wait('frame', lambda v: v['document'] and v['pattern'] and v['source_frame'])
        after = len(client.events)
        client.titles(8, after)
        unique = client.numbered_frames(5)
        after = len(client.events)
        client.command('navigate ' + base + '/damage.html', 'navigate-queued', lambda v: v['ok'])
        client.wait('load', lambda v: v['status'] == 200 and v['document'] > first['document'], after=after)
        client.wait('frame', lambda v: v['document'] > first['document'] and v['split_pattern'] and
                    v['left_frame'] != v['right_frame'], after=after)
        client.command('retain on', 'retaining', lambda v: v['on'])
        held = client.retained(6)
        after = len(client.events)
        client.titles(15, after)
        latest = max(v['sequence'] for v in held)
        client.command('release presentation', 'released')
        after = len(client.events)
        client.titles(10, after)
        assert not any(v['event'] == 'frame' for v in client.events[after:]), 'recorder lease released too early'
        assert len(client.held()) == 3
        client.command('retain off', 'retaining', lambda v: not v['on'])
        after = len(client.events)
        client.command('release recorder', 'released')
        recovered = client.wait('frame', lambda v: v['split_pattern'] and v['dropped'] > 0,
                                after=after)
        assert recovered['sequence'] > latest + 1, (latest, recovered)
        assert (recovered['left_frame'] - recovered['right_frame']) % 250 in (1, 249), recovered
        assert recovered['bytes'] == recovered['stride'] * recovered['height']
        client.command('retain on', 'retaining', lambda v: v['on'])
        old = client.retained(6)
        client.titles(10, len(client.events))
        generation = max(v['generation'] for v in old)
        after = len(client.events)
        client.command('configure 192 100 1.5', 'configure-queued', lambda v: v['ok'])
        geometry = client.wait('configured', lambda v: v['generation'] > generation and v['scale'] == 1.5,
                               after=after)
        assert len(client.held()) == 6
        client.command('retain off', 'retaining', lambda v: not v['on'])
        client.command('release presentation', 'released')
        assert len(client.held()) == 3
        after = len(client.events)
        client.command('release recorder', 'released')
        resized = client.wait('frame', lambda v: v['generation'] == geometry['generation'] and v['split_pattern'], after=after)
        assert (resized['left_frame'] - resized['right_frame']) % 250 in (1, 249), resized
        assert (resized['width'], resized['height'], resized['stride'], resized['bytes']) == (288, 150, 1152, 172800), resized
        after = len(client.events)
        client.command('configure 240 120 1.2', 'configure-queued', lambda v: v['ok'])
        fractional_geometry = client.wait('configured', lambda v: abs(v['scale'] - 1.2) < 1e-6, after=after)
        fractional = client.wait('frame', lambda v: v['generation'] == fractional_geometry['generation'] and v['split_pattern'], after=after)
        assert (fractional['width'], fractional['height'], fractional['stride']) == (288, 144, 1152), fractional
        client.command('retain on', 'retaining', lambda v: v['on'])
        client.retained(6)
        client.titles(8, len(client.events))
        assert client.held()
        processes = OwnedProcesses(client.process.pid, out)
        client.send('close')
        client.wait('closed', lambda v: v['reason'] == 'closed')
        processes.exited()
        assert client.held(), 'retained frames vanished at session close'
        names = [v['event'] for v in client.events]
        assert names.index('stream-closed') < names.index('closed'), names
        control_threads = {v['thread'] for v in client.events if v['event'] in ('state', 'title', 'load', 'closed')}
        stream_threads = {v['thread'] for v in client.events if v['event'] in ('configured', 'frame', 'stream-closed')}
        assert len(control_threads) == len(stream_threads) == 1 and control_threads != stream_threads
        client.finish()
        return [{'case': 'windowless-unique-numbered-cpu-frames', 'first': first, 'unique_source_frames': len(unique)},
                {'case': 'independent-presentation-recorder-leases-and-full-recovery', 'recovered': recovered},
                {'case': 'resize-scale-with-retired-leases', 'configured': geometry, 'frame': resized},
                {'case': 'fractional-native-float-geometry', 'configured': fractional_geometry, 'frame': fractional},
                {'case': 'retained-pixels-after-close-and-separate-serialized-stream-sequence',
                 'control_threads': list(control_threads), 'stream_threads': list(stream_threads)}]
    finally:
        client.dispose()
        if processes is not None:
            processes.close()
        (evidence / 'events.json').write_text(json.dumps(client.events, indent=2) + '\n')


def input_checks(out, evidence, base, server):
    evidence.mkdir()
    client = Client(out, evidence)
    processes = None
    capture = 9876543000
    receipts = []

    def state(predicate=lambda _: True, after=0, view=1):
        event = client.wait('title', lambda v: v.get('view') == view and v['title'].startswith('INPUT:') and
                            predicate(json.loads(v['title'][6:])), after=after)
        return event, json.loads(event['title'][6:])

    def geometry(view=1):
        return next(v for v in reversed(client.events) if v['event'] == 'configured' and v.get('view') == view)

    def send(kind, arguments='', source='app', document=None, generation=None, view=1):
        nonlocal capture
        capture += 17
        if document is None:
            document = next(v['document'] for v in reversed(client.events)
                            if v['event'] == 'title' and v.get('view') == view)
        if generation is None:
            generation = geometry(view)['generation']
        after = len(client.events)
        queued = client.command(f'input {view} {source} {document} {generation} {capture} {kind} {arguments}', 'queued-input')
        assert queued['id'] > 0, queued
        receipt = client.wait('interaction', lambda v: v['id'] == queued['id'] and v['view'] == view, after=after)
        assert receipt['capture_us'] == capture and receipt['source'] == source and receipt['kind'] == kind, receipt
        assert receipt['document'] == document and receipt['generation'] == generation, receipt
        assert (receipt['dispatch_us'] == 0) == (receipt['outcome'] == 'retired'), receipt
        assert sum(v['event'] == 'interaction' and v['view'] == view and v['id'] == queued['id']
                   for v in client.events) == 1
        receipts.append(receipt)
        return receipt

    def center(snapshot, element):
        rectangle = snapshot['rectangles'][element]
        # Synthetic app presentation transform, inverted before native DIP input.
        sx, sy, scale = 37, 23, 1.75
        presented_x = (rectangle['x'] + rectangle['width'] / 2) * scale + sx
        presented_y = (rectangle['y'] + rectangle['height'] / 2) * scale + sy
        return round((presented_x - sx) / scale), round((presented_y - sy) / scale)

    def click(snapshot, element, source='app'):
        x, y = center(snapshot, element)
        down = send('pointer', f'down {x} {y} 0 0 1 16', source)
        up = send('pointer', f'up {x} {y} 0 0 1 0', source)
        assert down['outcome'] == up['outcome'] == 'accepted', (down, up)
        return up

    def pixel(snapshot, receipt, color):
        rectangle = snapshot['rectangles']['click']
        x = int((rectangle['x'] + 5) * snapshot['dpr'])
        y = int((rectangle['y'] + 5) * snapshot['dpr'])
        deadline = time.monotonic() + 10
        while True:
            value = client.command(f'pixel 1 {x} {y}', 'pixel')
            if (value['ok'] and value['capture_us'] >= receipt['dispatch_us'] and
                    (value['r'], value['g'], value['b'], value['a']) == (*color, 255)):
                return value
            assert time.monotonic() < deadline, (receipt, value, color)
            client.pump(0.02)

    try:
        assert client.wait('prepared')['stream']
        client.wait('configured')
        client.command('configure 480 320 1', 'configure-queued', lambda v: v['ok'])
        client.wait('configured', lambda v: v['width'] == 480 and v['height'] == 320)
        after = len(client.events)
        client.command('navigate ' + base + '/input.html', 'navigate-queued', lambda v: v['ok'])
        page, snapshot = state(after=after)
        client.wait('frame', lambda v: v['document'] == page['document'] and v['width'] == 480, after=after)
        assert send('focus', '1')['outcome'] == 'accepted'
        before = len(client.events)
        action = click(snapshot, 'click')
        _, snapshot = state(lambda v: v['clicks'] == 1, after=before)
        first_pixel = pixel(snapshot, action, (32, 180, 96))
        old_generation = geometry()['generation']
        after = len(client.events)
        client.command('configure 520 360 1.5', 'configure-queued', lambda v: v['ok'])
        client.wait('configured', lambda v: v['generation'] > old_generation and v['scale'] == 1.5, after=after)
        _, snapshot = state(lambda v: v['dpr'] == 1.5, after=after)
        x, y = center(snapshot, 'click')
        stale = send('pointer', f'down {x} {y} 0 0 1 16', generation=old_generation)
        assert stale['outcome'] == 'retired' and not stale['dispatch_us'], stale
        before = len(client.events)
        action = click(snapshot, 'click', 'agent')
        _, snapshot = state(lambda v: v['clicks'] == 2, after=before)
        scaled_pixel = pixel(snapshot, action, (96, 64, 192))
        before = len(client.events)
        x, y = center(snapshot, 'cursor')
        assert send('pointer', f'move {x} {y} 0 0 0 0')['outcome'] == 'accepted'
        cursor = client.wait('cursor', lambda v: v['view'] == 1 and v['bytes'] > 0, after=before)
        assert cursor['bytes'] == cursor['width'] * cursor['height'] * 4
        assert (cursor['b'], cursor['g'], cursor['r'], cursor['a']) == (80, 30, 240, 255), cursor
        assert 0 <= cursor['hotspot_x'] < cursor['width'] and 0 <= cursor['hotspot_y'] < cursor['height']
        click(snapshot, 'edit')
        assert send('key', '0 65 38 0 0 2 0 1')['outcome'] == 'accepted'
        assert send('key', '3 65 38 65 65 2 0 1')['outcome'] == 'accepted'
        assert send('key', '2 65 38 0 0 0 0 1')['outcome'] == 'accepted'
        _, snapshot = state(lambda v: v['text'] == 'A')
        before = len(client.events)
        cjk = '漢🙂'
        assert send('ime-set', f'{json.dumps(cjk, ensure_ascii=False)} 3 3 -1 -1')['outcome'] == 'accepted'
        bounds = client.wait('ime-bounds', lambda v: v['view'] == 1 and v['bounds'], after=before)
        edit = snapshot['rectangles']['edit']
        units = len(cjk.encode('utf-16-le')) // 2
        assert bounds['to'] - bounds['from'] == units and len(bounds['bounds']) == units, bounds
        assert any(r[2] > 0 for r in bounds['bounds']), bounds
        assert all(edit['x'] <= r[0] <= edit['x'] + edit['width'] and
                   edit['y'] <= r[1] <= edit['y'] + edit['height'] and r[2] >= 0 and r[3] > 0
                   for r in bounds['bounds']), (edit, bounds)
        assert send('ime-commit', f'{json.dumps(cjk, ensure_ascii=False)} 0 -1 -1')['outcome'] == 'accepted'
        _, snapshot = state(lambda v: v['text'] == 'A' + cjk)
        assert send('ime-set', '"´" 1 1 -1 -1')['outcome'] == 'accepted'
        assert send('ime-set', '"é" 1 1 -1 -1')['outcome'] == 'accepted'
        assert send('ime-commit', '"é" 0 -1 -1')['outcome'] == 'accepted'
        _, snapshot = state(lambda v: v['text'] == 'A' + cjk + 'é')
        assert any(v[0] == 'compositionend' and v[1] == cjk for v in snapshot['composed']), snapshot
        before = len(client.events)
        assert send('ime-set', '"X" 1 1 -1 -1')['outcome'] == 'accepted'
        state(lambda v: v['text'] == 'A' + cjk + 'éX', after=before)
        before = len(client.events)
        assert send('ime-cancel')['outcome'] == 'accepted'
        state(lambda v: v['text'] == 'A' + cjk + 'é', after=before)
        assert send('ime-set', '"Z" 1 1 -1 -1')['outcome'] == 'accepted'
        assert send('ime-finish', '0')['outcome'] == 'accepted'
        _, snapshot = state(lambda v: v['text'] == 'A' + cjk + 'éZ')
        composed_text = snapshot['text']
        before = len(client.events)
        x, y = center(snapshot, 'touch')
        assert send('touch', f'7 1 {x} {y} 0 0.5 1 1 0 0 0')['outcome'] == 'accepted'
        assert send('touch', f'7 0 {x} {y} 0 0 1 1 0 0 0')['outcome'] == 'accepted'
        _, snapshot = state(lambda v: v['touches'] == 1, after=before)
        assert send('touch', f'7 2 {x} {y} 0 0.5 1 1 0 0 0')['outcome'] == 'rejected:touch-order'
        before = len(client.events)
        x, y = center(snapshot, 'capture')
        assert send('pointer', f'down {x} {y} 0 0 1 16')['outcome'] == 'accepted'
        assert send('pointer', f'move {x + 1} {y} 0 0 0 16')['outcome'] == 'accepted'
        state(lambda v: v['captureGot'] > 0, after=before)
        # Pinned CEF's MouseCaptureLost clears legacy widget/plugin capture;
        # it is not Element.releasePointerCapture. Keep that native dispatch
        # receipt distinct from the DOM capture release caused by pointer-up.
        capture_notification = send('capture-lost')
        assert capture_notification['outcome'] == 'accepted'
        send('pointer', f'up {x} {y} 0 0 1 0')
        _, snapshot = state(lambda v: v['captureLost'] > 0, after=before)
        before = len(client.events)
        click(snapshot, 'select')
        popup = client.wait('popup', lambda v: v['view'] == 1 and v['visible'] and v['width'] > 0 and v['height'] > 0, after=before)
        popup_frame = client.wait('frame', lambda v: v['view'] == 1 and v['surface'] == 1 and
                                  v['generation'] == popup['generation'], after=before)
        px, py = popup['width'] // 2, int(popup['height'] * 5 / 6)
        before = len(client.events)
        down = send('pointer', f'down {px} {py} 1 0 1 16')
        up = send('pointer', f'up {px} {py} 1 0 1 0')
        assert down['outcome'] == 'accepted', down
        assert up['outcome'] in ('accepted', 'retired'), up
        _, snapshot = state(lambda v: v['selected'] == 'c', after=before)
        client.wait('popup', lambda v: v['view'] == 1 and not v['visible'], after=before)
        before = len(client.events)
        click(snapshot, 'window')
        window = client.wait('window-open', lambda v: v['view'] == 1, after=before)
        _, snapshot = state(lambda v: v['originalProxy'] and v['openerToken'], after=before)
        assert window['url'] == base + '/child.html' and window['gesture'], window
        client.command(f'window {window["id"]} attach 256 160 1.5', 'window-attach-queued', lambda v: v['ok'])
        client.wait('view-ready', lambda v: v['view'] == window['id'], after=before)
        child = client.wait('title', lambda v: v['view'] == window['id'] and v['title'].startswith('CHILD:'), after=before)
        assert json.loads(child['title'][6:])['token'] == 'original-opener-token', child
        child_frame = client.wait('frame', lambda v: v['view'] == window['id'] and v['width'] == 384 and v['height'] == 240, after=before)
        client.send(f'close-view {window["id"]}')
        state(lambda v: v['childClosed'])
        before = len(client.events)
        click(snapshot, 'deny')
        denied = client.wait('window-open', lambda v: v['view'] == 1, after=before)
        client.command(f'window {denied["id"]} deny', 'window-deny-called')
        _, snapshot = state(lambda v: v['childClosed'] and v['windows'] == 2, after=before)
        before = len(client.events)
        click(snapshot, 'blank')
        blank = client.wait('window-open', lambda v: v['view'] == 1, after=before)
        state(lambda v: v['blankOpener'] and v['windows'] == 3, after=before)
        assert blank['url'] in ('', 'about:blank'), blank
        client.command(f'window {blank["id"]} attach 160 100 1', 'window-attach-queued', lambda v: v['ok'])
        client.wait('title', lambda v: v['view'] == blank['id'] and v['title'] == 'BLANK_WRITTEN', after=before)
        client.wait('frame', lambda v: v['view'] == blank['id'] and v['width'] == 160 and v['height'] == 100, after=before)
        written = client.command(f'pixel {blank["id"]} 5 80', 'pixel')
        assert (written['r'], written['g'], written['b'], written['a']) == (120, 40, 200, 255), written
        client.send(f'close-view {blank["id"]}')
        _, snapshot = state(lambda v: v['childClosed'] and v['windows'] == 3, after=before)
        before = len(client.events)
        click(snapshot, 'window')
        retired = client.wait('window-open', lambda v: v['view'] == 1, after=before)
        client.command('navigate ' + base + '/input.html?retired=1', 'navigate-queued', lambda v: v['ok'])
        retirement = client.wait('window-retired', lambda v: v['id'] == retired['id'], after=before)
        active_page, snapshot = state(lambda v: v['windows'] == 0, after=before)
        assert not client.command(f'window {retired["id"]} attach 160 100 1', 'window-attach-queued')['ok']
        before = len(client.events)
        old_generation = geometry()['generation']
        with server.click_lock:
            previous_clicks = server.clicks
        client.command('navigate ' + base + '/pending-input.html', 'navigate-queued', lambda v: v['ok'])
        assert server.navigation_waiting.wait(30), 'navigation did not reach the pending fixture'
        pending_geometry = client.wait('configured', lambda v: v['generation'] > old_generation, after=before)
        x, y = center(snapshot, 'click')
        pending_refusals = []
        # The old visible document and a speculative replacement ID must neither
        # dispatch into the still-visible old page while navigation is pending.
        for document in (active_page['document'], active_page['document'] + 1):
            for action, modifiers in (('down', 16), ('up', 0)):
                refused = send('pointer', f'{action} {x} {y} 0 0 1 {modifiers}',
                               document=document, generation=pending_geometry['generation'])
                assert refused['outcome'] in ('rejected:document-not-ready', 'retired'), refused
                pending_refusals.append(refused)
        with server.click_lock:
            assert server.clicks == previous_clicks, 'pending navigation dispatched a click to its old page'
        server.navigation_release.set()
        replacement = client.wait('title', lambda v: v.get('view') == 1 and
                                  v['document'] != active_page['document'] and v['title'].startswith('INPUT:'), after=before)
        snapshot = json.loads(replacement['title'][6:])
        # A script title can arrive before the replacement's compositor hit-test
        # data. Exercise scrolling on a presented document, not during its load.
        client.wait('frame', lambda v: v['view'] == 1 and v['document'] == replacement['document'] and
                    v['generation'] == pending_geometry['generation'], after=before)
        before = len(client.events)
        assert send('wheel', '260 300 0 0 -180 0', source='agent')['outcome'] == 'accepted'
        _, scrolled = state(lambda v: v['scrollY'] > 0, after=before)
        before = len(client.events)
        assert send('focus', '0')['outcome'] == 'accepted'
        state(lambda v: not v['focused'], after=before)
        assert send('focus', '1')['outcome'] == 'accepted'
        processes = OwnedProcesses(client.process.pid, out)
        client.send('close'); client.wait('closed', lambda v: v['reason'] == 'closed'); processes.exited()
        client.finish()
        for view in {v['view'] for v in receipts}:
            ordered = [v for v in receipts if v['view'] == view]
            assert [v['id'] for v in ordered] == sorted({v['id'] for v in ordered})
            dispatched = [v['dispatch_us'] for v in ordered if v['dispatch_us']]
            assert dispatched == sorted(dispatched)
        return [{'case': 'native-app-agent-click-key-focus-capture-touch-wheel', 'receipts': len(receipts),
                 'first_response_pixel': first_pixel, 'scaled_response_pixel': scaled_pixel,
                 'native_legacy_capture_notification': capture_notification, 'scrollY': scrolled['scrollY']},
                {'case': 'utf16-cjk-emoji-dead-key-cancel-finish-and-caret-bounds', 'text': composed_text, 'bounds': bounds},
                {'case': 'copied-custom-cursor-and-separate-select-popup-hit-testing', 'cursor': cursor, 'popup': popup, 'frame': popup_frame},
                {'case': 'preserved-window-open-opener-proxy-placement-and-denial', 'window': window, 'child': child, 'frame': child_frame},
                {'case': 'blank-document-write-survives-attachment', 'window': blank, 'pixel': written},
                {'case': 'original-opener-retirement-refuses-pending-attachment', 'retirement': retirement},
                {'case': 'pending-navigation-cannot-dispatch-into-old-document', 'receipts': pending_refusals}]
    finally:
        server.navigation_release.set()
        client.dispose()
        if processes is not None:
            processes.close()
        (evidence / 'events.json').write_text(json.dumps(client.events, indent=2) + '\n')


@contextmanager
def stopped_control(client, out, *, with_receiver=False):
    with_processes = OwnedProcesses(client.process.pid, out)
    try:
        (browser, handle), = [(row, fd) for row, fd in zip(with_processes.members, with_processes.handles)
                             if row['exe'].endswith('/alloy_guest_engine') and row['role'] == 'browser']
        proc = Path('/proc') / str(browser['pid'])
        # Guest engine's private control endpoint (alloy_guest_runtime.h).
        control = os.readlink(proc / 'fd' / '198').removeprefix('socket:[').removesuffix(']')

        def buffered():
            rows = subprocess.check_output(['ss', '-xanH'], text=True).splitlines()
            row, = [row.split() for row in rows if len(row.split()) > 5 and row.split()[5] == control]
            return int(row[2])

        signal.pidfd_send_signal(handle, signal.SIGSTOP)
        try:
            deadline = time.monotonic() + 5
            while '\nState:\tT' not in (proc / 'status').read_text():
                assert time.monotonic() < deadline, 'engine did not stop'
                time.sleep(.01)
            yield (buffered, browser['pid'], control) if with_receiver else buffered
        finally:
            signal.pidfd_send_signal(handle, signal.SIGCONT)
    finally:
        with_processes.close()


def wait_for_buffered_command(buffered, before):
    deadline = time.monotonic() + 5
    while buffered() <= before:
        assert time.monotonic() < deadline, 'command never reached the stopped engine socket'
        time.sleep(.01)


def retire_buffered_press(client, out, x, y):
    with stopped_control(client, out, with_receiver=True) as (buffered, pid, inode):
        before = buffered()
        assert before == 0, 'control lane was not quiet before the press'
        press = client.command(f'seat press {x} {y}', 'seat-command')
        assert press['id'], press
        wait_for_buffered_command(buffered, before)
        receipt = client.command(f'seat buffered {pid} {inode} {press["id"]}', 'seat-button-buffered')
        assert receipt['id'] == press['id'], ('exact seat button did not reach the stopped engine', receipt)
        client.command('seat retire', 'seat-command')
    return press['id']


def close_racing_press(client, out, page, geometry, snapshot, server, native_first,
                       session_close=False):
    target = page['view']
    close = 'close' if session_close else f'close-view {target}'
    rect = snapshot['rectangles']['capture']
    x, y = round(rect['x'] + 10), round(rect['y'] + 10)
    server.native_press.clear()
    client.command('ready-barrier 2', 'ready-barrier', lambda v: v['view'] == 2)
    with stopped_control(client, out) as buffered:
        before = buffered()
        client.command('create-view', 'create-queued', lambda v: v['ok'])
        wait_for_buffered_command(buffered, before)
        before = buffered()
        press = client.command(f'input {target} app {page["document"]} {geometry["generation"]} '
                               f'123456 pointer down {x} {y} 0 0 1 16', 'queued-input')
        assert press['id']
        wait_for_buffered_command(buffered, before)
        if not native_first:
            client.send(close)
            # FIFO on the fixture's stdin lane: close has already revoked the
            # original view before this acknowledgement.
            client.command('ready-barrier 0', 'ready-barrier', lambda v: not v['view'])
    if native_first:
        try:
            client.wait('ready-blocked', lambda v: v['view'] == 2)
            assert server.native_press.wait(5), 'the press did not reach the original page'
            assert not any(v['event'] == 'interaction' and v['id'] == press['id'] for v in client.events)
            client.send(close)
        finally:
            client.command('ready-barrier 0', 'ready-barrier', lambda v: not v['view'])
    result = client.wait('interaction', lambda v: v['id'] == press['id'])
    assert result['outcome'] == ('accepted' if native_first else 'retired'), result
    assert bool(result['dispatch_us']) == native_first, result
    stream_closed = client.wait('stream-closed', lambda v: v['view'] == target)
    assert client.events.index(result) < client.events.index(stream_closed)
    if session_close:
        closed = client.wait('closed', lambda v: v['reason'] == 'closed')
        assert client.events.index(stream_closed) < client.events.index(closed)
    assert [v for v in client.events if v['event'] == 'interaction' and v['view'] == target and
            v['id'] == press['id']] == [result]
    assert server.native_press.is_set() == native_first


def held_touch_epoch(client, geometry, page, snapshot, action, state, switch):
    rectangle = snapshot['rectangles']['touch']
    x = round(rectangle['x'] + rectangle['width'] / 2)
    y = round(rectangle['y'] + 10)
    action('touch', f'7 1 {x} {y} 0 0.5 1 1 0 0 0')
    mark = len(client.events)
    next_geometry = switch(mark)
    assert next_geometry['generation'] > geometry['generation']
    late = client.command(f'input 1 app {page["document"]} {geometry["generation"]} 123457 '
                          f'touch 7 0 {x} {y} 0 0 1 1 0 0 0', 'queued-input')
    terminal = client.wait('interaction', lambda v: v['id'] == late['id'])
    assert terminal['outcome'] == 'retired' and not terminal['dispatch_us'], terminal
    # The stale release tests the control boundary above. Hit-test the new
    # press only once this document has a picture in the replacement epoch;
    # OnConfigured alone does not mean the renderer has applied the resize.
    if next_geometry['width'] != geometry['width'] or next_geometry['height'] != geometry['height']:
        client.wait('frame', lambda v: v['view'] == page['view'] and v['document'] == page['document'] and
                    v['surface'] == 0 and v['generation'] == next_geometry['generation'], after=mark)
    action('touch', f'7 1 {x} {y} 0 0.5 1 1 0 0 0', generation=next_geometry['generation'])
    action('touch', f'7 0 {x} {y} 0 0 1 1 0 0 0', generation=next_geometry['generation'])
    state(lambda v: v['touchCancels'] == 1 and v['touches'] == 1, mark)


def window_open_check(client, page, snapshot, action, state):
    rectangle = snapshot['rectangles']['window']
    x = round(rectangle['x'] + rectangle['width'] / 2)
    y = round(rectangle['y'] + rectangle['height'] / 2)
    mark = len(client.events)
    action('pointer', f'down {x} {y} 0 0 1 16')
    action('pointer', f'up {x} {y} 0 0 1 0')
    window = client.wait('window-open', lambda v: v['view'] == page['view'], after=mark)
    state(lambda v: v['originalProxy'] and v['openerToken'], mark)
    assert window['gesture'] and window['url'].endswith('/child.html'), window
    child_id = window['id']
    client.command(f'window {child_id} attach 256 160 1.5', 'window-attach-queued', lambda v: v['ok'])
    client.wait('view-ready', lambda v: v['view'] == child_id, after=mark)
    child = client.wait('title', lambda v: v['view'] == child_id and v['title'].startswith('CHILD:'), after=mark)
    assert json.loads(child['title'][6:])['token'] == 'original-opener-token', child
    client.wait('frame', lambda v: v['view'] == child_id and v['width'] == 384 and v['height'] == 240,
                after=mark)
    client.send(f'close-view {child_id}')
    state(lambda v: v['childClosed'], mark)


def resize_touch_view(client, mark):
    client.command('configure 540 370 1', 'configure-queued', lambda v: v['ok'])
    return client.wait('configured', lambda v: v['width'] == 540, after=mark)


def fallback_touch_view(client, out, geometry, page, mark):
    owned = OwnedProcesses(client.process.pid, out)
    try:
        owned.kill('gpu-process')
    finally:
        owned.close()
    picture = client.wait('recovery-frame', lambda v: v['view'] == page['view'] and
                          v['document'] == page['document'] and not v['gpu'], after=mark)
    assert picture['generation'] > geometry['generation'], picture
    return client.wait('configured', lambda v: v['generation'] == picture['generation'] and
                       v['width'] == geometry['width'] and v['height'] == geometry['height'], after=mark)


def recovery_overlap(out, evidence, base, node):
    evidence.mkdir()
    client = Client(out, evidence, ('--gpu-node', node))
    try:
        assert client.wait('prepared')['gpu_pictures']
        first = client.wait('view-ready')['view']
        client.wait('configured', lambda v: v['view'] == first)
        client.command(f'navigate-view {first} {base}/damage.html', 'navigate-queued', lambda v: v['ok'])
        live = client.wait('recovery-frame', lambda v: v['view'] == first and v['document'] and v['gpu'])
        client.command(f'cpu-barrier {first}', 'cpu-barrier', lambda v: v['view'] == first)
        owned = OwnedProcesses(client.process.pid, out)
        try:
            (evidence / 'injected.json').write_text(json.dumps(owned.kill('gpu-process')) + '\n')
        finally:
            owned.close()
        client.wait('recovery-frame', lambda v: v['view'] == first and not v['gpu'] and
                    v['generation'] > live['generation'])
        client.command('create-view', 'create-queued', lambda v: v['ok'])
        second = client.wait('view-ready', lambda v: v['view'] != first)['view']
        client.wait('configured', lambda v: v['view'] == second)
        client.command(f'navigate-view {second} {base}/damage.html', 'navigate-queued', lambda v: v['ok'])
        client.wait('recovery-frame', lambda v: v['view'] == second and v['document'] and not v['gpu'])
        client.send(f'close-view {first}')
        client.wait('view-closed', lambda v: v['view'] == first)
        client.command('cpu-barrier 0', 'cpu-barrier', lambda v: not v['view'])
        mark = len(client.events)
        client.wait('recovery-frame', lambda v: v['view'] == second and v['document'] and v['gpu'], after=mark)
        client.finish()
        return {'case': 'recovery-overlap', 'status': 'passed'}
    finally:
        client.dispose()
        (evidence / 'events.json').write_text(json.dumps(client.events, indent=2) + '\n')


def edge_checks(out, evidence, base, case, server=None, gpu_node=None):
    evidence.mkdir()
    client = Client(out, evidence, ('--gpu-node', gpu_node) if gpu_node else ())
    try:
        prepared = client.wait('prepared')
        if gpu_node:
            assert prepared['gpu_pictures'], prepared
        geometry = client.wait('configured')
        before = len(client.events)
        client.command('configure 520 360 1', 'configure-queued', lambda v: v['ok'])
        geometry = client.wait('configured', lambda v: v['width'] == 520, after=before)
        if case in ('seat-retirement', 'queued-seat-retirement', 'in-flight-seat-retirement'):
            client.command('seat-track-frames', 'seat-tracking')
        after = len(client.events)
        fixture = '/input.html' + ('?timing' if case == 'popup-timing' else
                                   '?close-race' if case.startswith('close-') or
                                   case == 'session-close-after-native' else '')
        client.command('navigate ' + base + fixture, 'navigate-queued', lambda v: v['ok'])
        page = client.wait('title', lambda v: v['title'].startswith('INPUT:'), after=after)
        snapshot = json.loads(page['title'][6:])
        frame = client.wait('recovery-frame' if gpu_node else 'frame',
                            lambda v: v['view'] == page['view'] and v['document'] == page['document'] and
                            (not gpu_node or v['gpu']), after=after)
        geometry = next(v for v in reversed(client.events) if v['event'] == 'configured'
                        and v['view'] == page['view'])

        def action(kind, arguments='', document=None, outcomes=('accepted',), generation=None):
            queued = client.command(
                f'input 1 app {page["document"] if document is None else document} '
                f'{geometry["generation"] if generation is None else generation} '
                f'123456 {kind} {arguments}', 'queued-input')
            assert queued['id'] > 0, queued
            receipt = client.wait('interaction', lambda v: v['id'] == queued['id'])
            assert receipt['outcome'] in outcomes, receipt
            return receipt

        def state(predicate, after):
            return client.wait('title', lambda v: v['title'].startswith('INPUT:') and
                               predicate(json.loads(v['title'][6:])), after=after)

        action('focus', '1')
        if case == 'empty-text':
            action('ime-empty')
        elif case in ('close-before-native', 'close-after-native', 'session-close-after-native'):
            close_racing_press(client, out, page, geometry, snapshot, server,
                               native_first=case != 'close-before-native',
                               session_close=case == 'session-close-after-native')
        elif case == 'window-open':
            window_open_check(client, page, snapshot, action, state)
        elif case == 'held-touch-epoch':
            held_touch_epoch(client, geometry, page, snapshot, action, state,
                             lambda mark: resize_touch_view(client, mark))
        elif case == 'held-touch-picture-kind':
            client.command('create-view', 'create-queued', lambda v: v['ok'])
            blocker = client.wait('view-ready', lambda v: v['view'] != page['view'])['view']
            client.wait('configured', lambda v: v['view'] == blocker)
            client.command(f'navigate-view {blocker} {base}/damage.html', 'navigate-queued', lambda v: v['ok'])
            client.wait('recovery-frame', lambda v: v['view'] == blocker and v['document'] and v['gpu'])
            # Prevent recovery without blocking the touch stream's callbacks.
            client.command(f'cpu-barrier {blocker}', 'cpu-barrier', lambda v: v['view'] == blocker)
            action('focus', '1')
            held_touch_epoch(client, geometry, page, snapshot, action, state,
                             lambda mark: fallback_touch_view(client, out, geometry, page, mark))
            client.command('cpu-barrier 0', 'cpu-barrier', lambda v: not v['view'])
        elif case == 'touch-capture':
            rectangle = snapshot['rectangles']['touch']
            x, y = round(rectangle['x'] + rectangle['width'] / 2), round(rectangle['y'] + 10)
            action('touch', '7 1 -20 -20 0 0.5 1 1 0 0 0', outcomes=('rejected:invalid',))
            for terminal in (0, 3):
                before = len(client.events)
                action('touch', f'7 1 {x} {y} 0 0.5 1 1 0 0 0')
                action('touch', f'7 {terminal} -20 -20 0 0 1 1 0 0 0')
                if terminal == 0:
                    state(lambda v: v['touches'] == 1, before)
                else:
                    state(lambda v: v['touchCancels'] == 1, before)
            before = len(client.events)
            action('touch', f'7 1 {x} {y} 0 0.5 1 1 0 0 0')
            action('touch', f'7 0 {x} {y} 0 0 1 1 0 0 0')
            state(lambda v: v['touches'] == 2, before)
        elif case == 'pointer-capture':
            before = len(client.events)
            rectangle = snapshot['rectangles']['capture']
            x, y = round(rectangle['x'] + 10), round(rectangle['y'] + 10)
            action('pointer', 'down -20 -20 0 0 1 16', outcomes=('rejected:coordinates',))
            action('pointer', f'down {x} {y} 0 0 1 16')
            action('pointer', f'move {x + 1} {y} 0 0 0 16')
            state(lambda v: v['captureGot'] > 0, before)
            action('pointer', 'move -20 -20 0 0 0 16')
            action('pointer', 'up -20 -20 0 0 1 0')
            state(lambda v: v['captureLost'] > 0, before)
            before = len(client.events)
            action('pointer', f'down {x} {y} 0 0 1 16')
            action('pointer', f'move {x + 1} {y} 0 0 0 16')
            state(lambda v: v['captureGot'] > 1, before)
            action('capture-lost')
            action('pointer', 'move -20 -20 0 0 0 16', outcomes=('rejected:coordinates',))
            # Retiring the connector allowance does not promise DOM capture
            # release from CEF's legacy notification. Normal up still does that.
            action('pointer', f'up {x} {y} 0 0 1 0')
            state(lambda v: v['captureLost'] > 1, before)
        elif case in ('seat-retirement', 'queued-seat-retirement', 'in-flight-seat-retirement'):
            rectangle = snapshot['rectangles']['capture']
            x, y = round(rectangle['x'] + 10), round(rectangle['y'] + 10)
            client.send('seat-hold-frame')
            held = client.wait('seat-frame-held')
            assert held['generation'] == geometry['generation'], held
            assert client.command('seat create', 'seat-command')['target']
            if case == 'in-flight-seat-retirement':
                before = len(client.events)
                retired = retire_buffered_press(client, out, x, y)
                receipt = client.wait('interaction', lambda v: v['id'] == retired, after=before)
                if receipt['outcome'] == 'accepted':
                    state(lambda v: v['captureDown'] > 0, before)
                assert receipt['outcome'] == 'retired' and not receipt['dispatch_us'], (
                    'in-flight retired press reached native dispatch', receipt)
                assert client.command('seat create', 'seat-command')['target']
                action('pointer', f'down {x} {y} 0 0 1 16')
                action('pointer', f'up {x} {y} 0 0 1 0')
                state(lambda v: v['captureDown'] == 1, before)
                assert len([v for v in client.events[before:] if v['event'] == 'interaction' and
                            v['id'] == retired]) == 1
            elif case == 'queued-seat-retirement':
                client.command(f'seat retire-on-title {x} {y}', 'seat-command')
                button = snapshot['rectangles']['click']
                bx, by = round(button['x'] + 10), round(button['y'] + 10)
                action('pointer', f'down {bx} {by} 0 0 1 16')
                action('pointer', f'up {bx} {by} 0 0 1 0')
                queued = client.wait('seat-queued-and-retired')
                assert queued['id'], queued
                receipt = client.wait('interaction', lambda v: v['id'] == queued['id'])
                assert receipt['outcome'] == 'retired' and not receipt['dispatch_us'], (
                    'queued retired target reached native dispatch', receipt)
            else:
                down = client.command(f'seat press {x} {y}', 'seat-command')
                assert down['id'], down
                receipt = client.wait('interaction', lambda v: v['id'] == down['id'])
                assert receipt['outcome'] == 'accepted', receipt
                action('pointer', 'move -20 -20 0 0 0 16')
                client.command('seat retire', 'seat-command')
            assert client.command('seat create', 'seat-command')['target']
            action('pointer', 'move -20 -20 0 0 0 16', outcomes=('rejected:coordinates',))
        elif case == 'popup-timing':
            def feedback(generation, epoch, reference, begin, presented):
                return client.command(
                    f'feedback {page["document"]} {generation} {epoch} {reference} '
                    f'{begin} {begin} {begin + 100} {presented - 1000} {presented} 33333333 10',
                    'feedback-queued', lambda v: v['ok'])

            epoch = 91
            stamp = frame['capture_us']
            assert stamp > 2000
            before = len(client.events)
            feedback(geometry['generation'], epoch, stamp - 2000, stamp - 2000, stamp)
            # Match an actual native begin receipt, not a guessed clock.
            observed = client.wait('native-frame-clock', lambda v: v['epoch'] == epoch, after=before)
            for _ in range(12):
                reference = observed['begin'] + observed['interval']
                newer = client.wait('native-frame-clock', lambda v: v['begin'] >= reference, after=before)
                before = len(client.events)
                feedback(geometry['generation'], epoch, reference, observed['begin'] + 200, reference)
                observed = client.wait('native-frame-clock', lambda v: v['begin'] > newer['begin'], after=before)
                if observed['phased']:
                    break
            assert observed['phased'] and observed['budget'] > 0, observed

            select_rect = snapshot['rectangles']['select']
            sx, sy = round(select_rect['x'] + 10), round(select_rect['y'] + 10)
            before = len(client.events)
            action('pointer', f'down {sx} {sy} 0 0 1 16')
            action('pointer', f'up {sx} {sy} 0 0 1 0', outcomes=('accepted', 'retired'))
            popup = client.wait('popup', lambda v: v['visible'] and v['width'] > 0, after=before)
            assert popup['generation'] > geometry['generation'], popup
            popup_at = client.events.index(popup)
            rendered = client.wait('frame', lambda v: v['generation'] == popup['generation'] and
                                   v['surface'] == 1, after=popup_at)
            for _ in range(3):
                rendered = client.wait('frame', lambda v: v['generation'] == popup['generation'] and
                                       v['sequence'] > rendered['sequence'], after=popup_at)
            receipt_begin = len(client.events)
            stamp = rendered['capture_us']
            feedback(popup['generation'], epoch + 1, 1, stamp - 2000, stamp)
            replacement = client.wait('native-frame-clock', lambda v: v['epoch'] == epoch + 1,
                                      after=receipt_begin)
            assert not replacement['phased'], replacement
            assert not any(v['event'] == 'native-frame-clock' and v['epoch'] == epoch
                           for v in client.events[popup_at + 1:]), 'popup relabelled a retired phase receipt'
        elif case == 'open-list':
            # Whoever has the view drawn anew gets the list that is open, too, without touching it.
            select_rect = snapshot['rectangles']['select']
            sx, sy = round(select_rect['x'] + 10), round(select_rect['y'] + 10)
            before = len(client.events)
            action('pointer', f'down {sx} {sy} 0 0 1 16')
            action('pointer', f'up {sx} {sy} 0 0 1 0', outcomes=('accepted', 'retired'))
            client.wait('popup', lambda v: v['visible'] and v['width'] > 0, after=before)
            client.wait('frame', lambda v: v['surface'] == 1, after=before)
            for _ in range(5):
                time.sleep(0.5)  # A list that has just opened still draws by itself.
                before = len(client.events)
                client.command('configure 520 360 1', 'configure-queued', lambda v: v['ok'])
                geometry = client.wait('configured', after=before)
                for surface in (0, 1):
                    client.wait('frame', lambda v: v['surface'] == surface and
                                v['generation'] == geometry['generation'], after=before)
        elif case == 'resize-during-press':
            rectangle = snapshot['rectangles']['capture']
            x, y = round(rectangle['x'] + 10), round(rectangle['y'] + 10)
            before = len(client.events)
            action('pointer', f'down {x} {y} 0 0 1 16')
            action('pointer', f'move {x + 1} {y} 0 0 0 16')
            state(lambda v: v['captureGot'] == 1, before)
            old = geometry['generation']
            client.command('configure 540 370 1', 'configure-queued', lambda v: v['ok'])
            geometry = client.wait('configured', lambda v: v['width'] == 540)
            late = client.command(f'input 1 app {page["document"]} {old} 123457 pointer '
                                  f'up {x} {y} 0 0 1 0', 'queued-input')
            receipt = client.wait('interaction', lambda v: v['id'] == late['id'])
            assert receipt['outcome'] == 'retired' and not receipt['dispatch_us'], receipt
            action('pointer', 'move -20 -20 0 0 0 0', outcomes=('rejected:coordinates',))
            action('pointer', f'move {x} {y} 0 0 0 0')
            action('pointer', f'down {x} {y} 0 0 1 16')
            action('pointer', f'up {x} {y} 0 0 1 0')
        elif case == 'non-committing-navigation':
            before = len(client.events)
            client.command('navigate ' + base + '/no-content', 'navigate-queued', lambda v: v['ok'])
            load = client.wait('load', lambda v: v['document'] != page['document'], after=before)
            assert load['status'] in (-3, 0), load
            geometry = next(v for v in reversed(client.events) if v['event'] == 'configured')
            client.wait('frame', lambda v: v['document'] == load['document'] and
                        v['generation'] == geometry['generation'], after=before, timeout=10)
            old_document = page['document']
            page = load
            for event, modifiers in (('down', 16), ('up', 0)):
                action('pointer', f'{event} 20 20 0 0 1 {modifiers}', document=old_document,
                       outcomes=('retired',))
            action('pointer', 'down 20 20 0 0 1 16')
            action('pointer', 'up 20 20 0 0 1 0')
            state(lambda v: v['clicks'] == 1, before)
        elif case == 'full-budget-resize':
            before = len(client.events)
            client.command('configure 2048 1024 1', 'configure-queued', lambda v: v['ok'])
            geometry = client.wait('configured', lambda v: v['width'] == 2048, after=before)
            frame = client.wait('frame', lambda v: v['generation'] == geometry['generation'] and
                                v['bytes'] == 8 * 1024 * 1024, after=before, timeout=10)
            pixel = client.command('pixel 1 0 0', 'pixel')
            assert pixel['ok'] and pixel['generation'] == frame['generation'] and pixel['sequence'] >= frame['sequence'], (pixel, frame)
        else:
            raise AssertionError(case)
        if case != 'session-close-after-native':
            client.send('close')
            client.wait('closed')
        client.finish()
        return {'case': case, 'status': 'passed'}
    finally:
        client.dispose()
        (evidence / 'events.json').write_text(json.dumps(client.events, indent=2) + '\n')


def worker_renderers(processes):
    """A live fixture worker identifies its actual renderer, not Chromium's spare."""
    result = []
    for row, handle in zip(processes.members, processes.handles):
        # A snapshot taken before Chromium starts the renderer's threads may
        # still label that fork as a zygote. Use the live worker on the same
        # pinned process as positive evidence, not the old role label.
        if row['role'] not in ('renderer', 'zygote'):
            continue
        poll = select.poll()
        poll.register(handle, select.POLLIN)
        if poll.poll(0):
            continue
        try:
            names = [(task / 'comm').read_text().strip()
                     for task in (Path('/proc') / str(row['pid']) / 'task').iterdir()]
        except FileNotFoundError:
            continue
        if 'DedicatedWorker' in names and not poll.poll(0):
            result.append((row, handle))
    return result


def cross_site_crash(out, evidence, base, server):
    """A load that waits for its server outlives the crash of the page before, and reports itself once."""
    evidence.mkdir()
    client = Client(out, evidence)
    before = pending = None
    after = None
    receipt = {}
    try:
        assert client.wait('prepared')['stream']
        client.wait('configured')
        queued_a = client.command('navigate ' + base + '/custody-a.html', 'navigate-queued', lambda v: v['ok'])
        first = client.wait('title', lambda v: v['title'] == 'CUSTODY_A')
        loaded = client.wait('load', lambda v: v['document'] == first['document'] and v['status'] == 200)
        first_frame = client.wait('frame', lambda v: v['document'] == first['document'])
        assert server.cross_site_executed_A.wait(30)
        before = OwnedProcesses(client.process.pid, out)
        workers = worker_renderers(before)
        assert len(workers) == 1, ('Cannot identify A renderer', before.members, workers)
        old, handle = workers[0]
        receipt.update(first=first, primary_url=base + '/custody-a.html', primary_renderer=old)
        after = len(client.events)
        # localhost and the numeric loopback are different Chromium sites.
        cross_site = base.replace('127.0.0.1', 'localhost') + '/custody-b.html'
        receipt['pending_url'] = cross_site
        queued_b = client.command('navigate ' + cross_site, 'navigate-queued', lambda v: v['ok'])
        assert server.cross_site_waiting.wait(30), 'B did not reach the held server'
        pending = OwnedProcesses(client.process.pid, out)
        # Snapshot identities before A dies. The held HTTP request can be
        # observed before B's renderer threads are initialized. The assertion
        # below identifies B positively within this exact pre-crash census.
        begun = client.wait('configured', lambda v: v['generation'] > first_frame['generation'], after=after, timeout=30)
        others = [row for row in pending.members if row['role'] in ('renderer', 'zygote')
                  and row['pid'] != old['pid']]
        assert others, ('No separate renderer while B is held', pending.members)
        receipt['pending_renderer_candidates'] = others
        signal.pidfd_send_signal(handle, signal.SIGKILL)
        poll = select.poll()
        poll.register(handle, select.POLLIN)
        assert poll.poll(30000), 'Original A renderer did not exit'
        # The guest knows of the crash, and the request is still open.
        client.wait('configured', lambda v: v['generation'] > begun['generation'], after=after, timeout=30)
        assert not [v for v in client.events[after:] if v['event'] == 'load'], client.events[after:]
        server.cross_site_release.set()
        # An HTTP marker emitted by B's real JS proves native commitment even
        # on the red build where NativeView suppresses its public title/frames.
        assert server.cross_site_executed_B.wait(30), 'Held B did not execute after A died'
        committed = worker_renderers(pending)
        assert len(committed) == 1 and committed[0][0] in others, committed
        receipt['committed_renderer'] = dict(committed[0][0], role='renderer')
        outcome = client.wait('load', lambda v: v['view'] == first['view'], after=after, timeout=30)
        assert outcome['status'] == 200 and outcome['document'] > first['document'], outcome
        receipt['outcome'] = outcome
        title = client.wait('title', lambda v: v['title'] == 'CUSTODY_B' and
                            v['document'] == outcome['document'], after=after, timeout=30)
        frame = client.wait('frame', lambda v: v['document'] == title['document'] and
                            v['generation'] > first_frame['generation'], after=after, timeout=30)
        pixel = client.command(f'pixel {title["view"]} 64 48', 'pixel')
        assert (pixel['r'], pixel['g'], pixel['b'], pixel['a']) == (25, 90, 170, 255), pixel
        client.send('close')
        client.wait('closed', lambda v: v['reason'] == 'closed')
        before.exited()
        pending.exited()
        client.finish()
        # Terminal close and reader drain, not a time-based quiet window.
        outcomes = [v for v in client.events[after:] if v['event'] == 'load' and v['view'] == first['view']]
        assert outcomes == [outcome], outcomes
        request_a, request_b = queued_a.get('request', 0), queued_b.get('request', 0)
        assert 0 < request_a < request_b and loaded.get('request') == request_a and \
            outcome.get('request') == request_b, ('one outcome per ID', queued_a, queued_b, loaded, outcomes)
        receipt.update(title=title, frame=frame, pixel=pixel, outcomes=outcomes, status='passed')
        return dict(case='old-primary-crash-during-held-cross-site-navigation', **receipt)
    finally:
        server.cross_site_release.set()
        client.dispose()
        for processes in (before, pending):
            if processes is not None:
                processes.close()
        if after is not None:
            receipt['observed_outcomes'] = [v for v in client.events[after:] if v['event'] == 'load']
        (evidence / 'adoption.json').write_text(json.dumps(receipt, indent=2) + '\n')
        (evidence / 'events.json').write_text(json.dumps(client.events, indent=2) + '\n')


def first_picture_input(out, evidence, base, server):
    """A page gets input also while its first picture is still held back."""
    evidence.mkdir()
    client = Client(out, evidence)
    try:
        client.wait('configured')
        client.command('navigate ' + base + '/held.html', 'navigate-queued', lambda v: v['ok'])
        page = client.wait('title', lambda v: v['title'] == 'HELD:')
        assert server.style_waiting.wait(30), 'the page did not ask for its style sheet'
        geometry = next(v for v in reversed(client.events) if v['event'] == 'configured')
        for arguments in ('focus 1', 'pointer down 20 20 0 0 1 16', 'pointer up 20 20 0 0 1 0',
                          'key 0 65 38 97 97 0 0 0'):
            queued = client.command(f'input 1 app {page["document"]} {geometry["generation"]} 1 {arguments}',
                                    'queued-input')
            receipt = client.wait('interaction', lambda v: v['id'] == queued['id'])
            assert receipt['outcome'] == 'accepted', receipt
        client.wait('title', lambda v: v['title'] == 'HELD:mousedown,mouseup,keydown', timeout=30)
        assert not server.style_release.is_set()
        server.style_release.set()
        client.wait('load', lambda v: v['document'] == page['document'] and v['status'] == 200)
        client.send('close')
        client.wait('closed')
        client.finish()
        return {'case': 'input-before-first-picture', 'status': 'passed'}
    finally:
        server.style_release.set()
        client.dispose()
        (evidence / 'events.json').write_text(json.dumps(client.events, indent=2) + '\n')


def moment_after_commit(out, evidence, base, server, rounds=5):
    """No picture of the page before carries the number of the page that has just taken its place.

    The new page is held back before its first picture, and the app has the view drawn anew meanwhile."""
    evidence.mkdir()
    client = Client(out, evidence)
    red, new = [200, 0, 0], [20, 60, 100]
    seen = []
    try:
        client.wait('configured')
        for turn in range(rounds):
            for site in ('same', 'other'):
                for again in ('no', 'same size', 'new size'):
                    server.style_waiting.clear()
                    server.style_release.clear()
                    before = len(client.events)
                    client.command(f'navigate {base}/red.html?{turn}', 'navigate-queued', lambda v: v['ok'])
                    old = client.wait('title', lambda v: v['title'] == 'RED', after=before)
                    client.wait('frame', lambda v: v['document'] == old['document'] and v['color'] == red, after=before)
                    before = len(client.events)
                    host = base if site == 'same' else base.replace('127.0.0.1', 'localhost')
                    client.command(f'navigate {host}/held.html?{turn}', 'navigate-queued', lambda v: v['ok'])
                    page = client.wait('title', lambda v: v['title'] == 'HELD:', after=before)
                    assert server.style_waiting.wait(30), 'the page did not ask for its style sheet'
                    if again != 'no':
                        for width in ((128, 128, 128) if again == 'same size' else (160, 144, 128)):
                            asked = len(client.events)
                            client.command(f'configure {width} 96 1', 'configure-queued', lambda v: v['ok'])
                            client.wait('configured', after=asked)
                    # Nothing has to come now. Whatever does come is judged below.
                    deadline = time.monotonic() + 1
                    while time.monotonic() < deadline:
                        client.pump(0.1)
                    held = len(client.events)
                    server.style_release.set()
                    client.wait('frame', lambda v: v['document'] == page['document'] and v['color'] == new, after=before)
                    pictures = [v for v in client.events[before:] if v['event'] == 'frame' and
                                v['document'] == page['document'] and v['surface'] == 0]
                    seen.append(dict(site=site, drawn_anew=again, old=old['document'], new=page['document'],
                                     judged=len(pictures),
                                     while_held=sum(v['event'] == 'frame' and v['document'] == page['document']
                                                    for v in client.events[before:held]),
                                     red_with_new_number=[{key: v[key] for key in ('sequence', 'generation', 'document',
                                                                                  'capture_us', 'color')}
                                                          for v in pictures if v['color'] == red]))
        for row in seen:
            print('MOMENT', json.dumps(row), flush=True)
        wrong = [row for row in seen if row['red_with_new_number']]
        assert not wrong, (f'{len(wrong)} of {len(seen)}: the old page under the number of the new one', wrong[0])
        client.send('close')
        client.wait('closed')
        client.finish()
        return {'case': 'moment-after-commit', 'status': 'passed', 'rounds': seen}
    finally:
        server.style_release.set()
        client.dispose()
        (evidence / 'moment.json').write_text(json.dumps(seen, indent=2) + '\n')
        (evidence / 'events.json').write_text(json.dumps(client.events, indent=2) + '\n')


def startup_failure(out, evidence):
    evidence.mkdir()
    library = evidence / 'refuse-eventfd.so'
    subprocess.run(['cc', '-shared', '-fPIC', str(REPO / 'tools/testdata/guest-stream/refuse-eventfd.c'),
                    '-o', str(library)], check=True)
    env = environment(evidence / 'runtime', out)
    env['LD_PRELOAD'] = str(library)
    try:
        result = subprocess.run([str(out / 'alloy_guest_stream_consumer')], input=b'quit\n',
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env, cwd=out, timeout=5)
    except subprocess.TimeoutExpired as error:
        (evidence / 'consumer.log').write_bytes(error.stdout or b'')
        raise AssertionError('consumer hung after session startup failure') from error
    (evidence / 'consumer.log').write_bytes(result.stdout)
    assert b'M3_EVENTFD_REFUSED' in result.stdout and result.returncode == 1, result
    return {'case': 'session-startup-failure-exits', 'status': 'passed'}


def run_stream_probe(out, evidence, check, gpu_node=None):
    evidence.mkdir(parents=True, mode=0o700, exist_ok=False)
    handler = partial(QuietHandler, directory=str(FIXTURES))
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), handler)
    server.daemon_threads = True
    server.navigation_waiting = threading.Event()
    server.navigation_release = threading.Event()
    server.cross_site_waiting = threading.Event()
    server.cross_site_release = threading.Event()
    server.cross_site_executed_A = threading.Event()
    server.cross_site_executed_B = threading.Event()
    server.style_waiting = threading.Event()
    server.style_release = threading.Event()
    server.click_lock = threading.Lock()
    server.clicks = 0
    server.native_press = threading.Event()
    worker = threading.Thread(target=server.serve_forever, daemon=True)
    worker.start()
    result = {'check': check, 'status': 'running'}
    start = time.monotonic()
    try:
        base = f'http://127.0.0.1:{server.server_port}'
        rows = frames(out, evidence, base) if check in ('frames', 'all') else []
        if check == 'recovery-overlap':
            rows.append(recovery_overlap(out, evidence / check, base, gpu_node))
        if check in ('resize-during-press', 'held-touch-epoch', 'held-touch-picture-kind',
                     'close-before-native', 'close-after-native', 'session-close-after-native',
                     'seat-retirement', 'queued-seat-retirement',
                     'in-flight-seat-retirement', 'popup-timing', 'open-list', 'window-open'):
            rows.append(edge_checks(out, evidence / check, base, check, server, gpu_node))
        if check in ('cross-site-crash', 'all'):
            rows.append(cross_site_crash(out, evidence / 'cross-site-crash', base, server))
        if check in ('first-picture-input', 'all'):
            rows.append(first_picture_input(out, evidence / 'first-picture-input', base, server))
        if check in ('moment-after-commit', 'all'):
            rows.append(moment_after_commit(out, evidence / 'moment-after-commit', base, server))
        if check in ('input', 'all'):
            rows.extend(input_checks(out, evidence / 'input', base, server))
        if check == 'all':
            for case in ('empty-text', 'touch-capture', 'pointer-capture', 'seat-retirement',
                         'queued-seat-retirement', 'in-flight-seat-retirement', 'popup-timing', 'open-list', 'resize-during-press',
                         'held-touch-epoch', 'close-before-native', 'close-after-native', 'session-close-after-native',
                         'non-committing-navigation', 'full-budget-resize'):
                rows.append(edge_checks(out, evidence / case, base, case, server))
            rows.append(startup_failure(out, evidence / 'startup-failure'))
        result.update(status='passed', cases=rows, seconds=time.monotonic() - start)
    except BaseException as error:
        result.update(status='failed', error=repr(error), seconds=time.monotonic() - start)
        raise
    finally:
        server.navigation_release.set()
        server.cross_site_release.set()
        server.style_release.set()
        server.shutdown()
        server.server_close()
        worker.join()
        (evidence / 'result.json').write_text(json.dumps(result, indent=2) + '\n')


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--check', choices=('frames', 'cross-site-crash', 'resize-during-press', 'held-touch-epoch',
                                            'close-before-native', 'close-after-native', 'session-close-after-native',
                                            *GPU_STREAM_CHECKS, 'input', 'first-picture-input', 'moment-after-commit',
                                            'window-open',
                                            'seat-retirement', 'queued-seat-retirement',
                                            'in-flight-seat-retirement', 'popup-timing', 'open-list', 'all'),
                        required=True)
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--gpu-node')
    args = parser.parse_args(argv)
    if (args.check in GPU_STREAM_CHECKS) != bool(args.gpu_node):
        parser.error('--gpu-node is required only for recovery-overlap and held-touch-picture-kind')
    out = args.out.resolve()
    validate_output(WORK, out, REPO)
    evidence = args.evidence.resolve()
    if not evidence.is_relative_to(WORK):
        parser.error('Evidence must stay in the assigned disk-backed guest workspace')
    run_stream_probe(out, evidence, args.check, args.gpu_node)
    print(STREAM_PASS, flush=True)


if __name__ == '__main__':
    main()
