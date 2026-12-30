#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Exercise real Wayland input against the interactive Alloy fixture."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from functools import partial
import http.server
import json
import os
import re
from pathlib import Path
import select
import signal
import subprocess
import sys
from tempfile import TemporaryDirectory
import threading
import time
from urllib.parse import parse_qs, urlsplit

from ark_media_test import MediaClient, ScratchTracker, environment
from bundle_interactive_harness import BundleInteractiveRun
from guest_test_support.media.devices import AudioService
from guest_test_support.media.input_checks import check_input
from guest_test_support.media.input_wayland import VirtualSeat
from guest_test_support.media.selection_fixture import SelectionFixture
from guest_test_support.report_token import ReportToken
from workspace import is_build_host, temp_path, validate_output, workspace_path


def wait(observe, process, seconds=25):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if result := observe():
            return result
        if process.poll() is not None:
            raise RuntimeError(f'child exited with {process.returncode}')
        time.sleep(.05)
    raise TimeoutError(f'no result from {observe}')


def stop(process, sig=signal.SIGTERM):
    if process.poll() is None:
        process.send_signal(sig)
        try:
            process.wait(6)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait(10)


def x11_display(stack, env, output):
    # Only the regular lane uses X11, for Chromium's native OS clipboard.
    # Both lanes still get the same virtual keyboard/pointer through Sway.
    log = stack.enter_context((output / 'xvfb.log').open('wb'))
    r, w = os.pipe()
    try:
        xvfb = subprocess.Popen(['Xvfb', '-nolisten', 'tcp', '-displayfd', str(w)],
                                env=env, pass_fds=(w,), stdout=log, stderr=log)
        stack.callback(stop, xvfb)
        if not select.select([r], [], [], 10)[0]:
            raise TimeoutError('Xvfb did not report a display')
        display = os.read(r, 32).strip().decode('ascii')
        if not display.isdecimal():
            raise RuntimeError('Xvfb did not start')
        env['DISPLAY'] = ':' + display
    finally:
        os.close(r)
        os.close(w)


class NativeClipboard:
    def __init__(self, stack, env, output, x11):
        self.stack, self.env = stack, env
        self.log = stack.enter_context((output / 'native-clipboard.log').open('wb'))
        if x11:
            args = ['xclip', '-selection', 'clipboard', '-target', 'UTF8_STRING']
            self.read, self.write = args + ['-out'], args + ['-quiet', '-in']
        else:
            self.read = ['wl-paste', '--no-newline', '--type', 'text/plain;charset=utf-8']
            self.write = ['wl-copy', '--foreground', '--type', 'text/plain;charset=utf-8']

    def get(self):
        result = subprocess.run(self.read, env=self.env, stdout=subprocess.PIPE,
                                stderr=self.log, timeout=5, check=False)
        return result.stdout if result.returncode == 0 else None

    def put(self, data):
        owner = subprocess.Popen(self.write, env=self.env, stdin=subprocess.PIPE,
                                 stdout=self.log, stderr=self.log)
        self.stack.callback(stop, owner)
        with owner.stdin:
            owner.stdin.write(data)
        wait(lambda: self.get() == data, owner, seconds=5)


class Fixture:
    def __init__(self, fixture, evidence):
        page = Path(__file__).parent / 'guest_test_support/media'
        logger = (page / 'input_observer.js').read_bytes().replace(b'</script>', b'<\\/script>')
        self.reports = ReportToken()
        self.page = self.reports.page(fixture.read_bytes() + b'\n<script>\n' + logger + b'\n</script>\n')
        self.rows = []
        self.evidence = evidence
        self.lock = threading.Lock()
        self.console_offset = 0
        self.console = None

    def events(self, path):
        with self.lock:
            if self.console and self.console.exists():
                with self.console.open('rb') as stream:
                    stream.seek(self.console_offset)
                    for line in stream:
                        if not line.endswith(b'\n'):
                            break
                        self.console_offset += len(line)
                        if line.startswith(b'ALLOY_INPUT_PAGE '):
                            self._record(json.loads(line.removeprefix(b'ALLOY_INPUT_PAGE ')))
            return [r for r in self.rows if r['path'] == path]

    def observe(self, row):
        with self.lock:
            self._record(row)

    def _record(self, row):
        self.rows.append(row)
        with (self.evidence / 'page.jsonl').open('a') as log:
            print(json.dumps(row), file=log)


class Handler(http.server.BaseHTTPRequestHandler):
    def __init__(self, fixture, *args):
        self.fixture = fixture
        super().__init__(*args)

    def log_message(self, message, *args):
        if self.command == 'GET':
            with (self.fixture.evidence / 'http.log').open('a') as log:
                print(message % args, file=log)

    def do_POST(self):
        url = urlsplit(self.path)
        if url.path != '/event':
            self.send_error(404)
            return
        if not self.fixture.reports.admit(self, parse_qs(url.query).get('report', [''])[0]):
            return
        self.fixture.observe(json.loads(self.rfile.read(int(self.headers['Content-Length']))))
        self.send_response(204)
        self.end_headers()

    def do_GET(self):
        if self.path not in ('/us', '/de'):
            self.send_error(404)
            return
        page = self.fixture.page
        self.send_response(200)
        self.send_header('Content-Type', 'text/html; charset=utf-8')
        self.send_header('Content-Length', str(len(page)))
        self.end_headers()
        self.wfile.write(page)


def perform(seat, ready, layout, env, fixture, path, process, clipboard):
    def target(name, fx, fy):
        x, y, width, height = ready[name]
        view_width, view_height = ready['size']
        return ((x + fx * width) * 960 / view_width, (y + fy * height) * 540 / view_height)

    left, y = target('draw', .2, .4)
    right, _ = target('draw', .8, .4)
    # Page readiness can precede the first input-eligible Wayland buffer. A
    # trusted pointermove proves the displayed page has acquired the pointer.
    def pointer_ready():
        seat.point(left + 2, y)
        seat.point(left, y)
        return any(r['type'] == 'pointermove' and r['target'] == 'draw' and
                   r['trusted'] for r in fixture.events(path))

    wait(pointer_ready, process)
    seat.point(left, y)
    seat.button(1)
    for i in range(1, 5):
        seat.point(left + (right - left) * i / 4, y)
    seat.button(0)
    seat.point(right - 25, y)
    seat.point(*target('list', .5, .4))
    seat.axis(0, 70, 1)
    time.sleep(.35)
    seat.axis(0, -70, -1)
    time.sleep(.35)
    # Chromium may coalesce wheel messages while the renderer is busy. Wait
    # for each expected delivery before the next input frame so the probe can
    # distinguish remainder carry from the final aggregate distance.
    def wheels(count):
        wait(lambda: sum(r['type'] == 'wheel' for r in fixture.events(path)) >= count,
             process, seconds=5)

    wheels(2)
    seat.axis(1, 3.75)
    wheels(3)
    seat.axis(1, 3.75)
    wheels(4)
    seat.axis(1)
    seat.axis(1, 1.75)
    wheels(5)
    seat.axis(1)
    seat.point(*target('field', .85, .5))
    seat.button(1)
    seat.button(0)
    seat.chord(30)  # KEY_A in both layouts
    seat.key(45, 1)
    seat.key(45, 0)
    seat.chord(44 if layout == 'us' else 21)  # XKB layout's logical Z
    seat.key(107, 1)  # End, to keep repeat separate from undo's selection
    seat.key(107, 0)
    seat.key(45, 1)
    time.sleep(1)
    # Anchor the release to this hold, then the repeat to the next press.
    sequence = max(r['seq'] for r in fixture.events(path))
    seat.key(45, 0)
    blur_window = check_repeat_blur(seat, env, fixture, path, process, sequence)
    seat.point(*target('field', .85, .5))
    seat.button(1)
    seat.button(0)
    return check_clipboard(seat, clipboard, fixture, path, process), blur_window


def check_repeat_blur(seat, env, fixture, path, process, sequence):
    released = input_event(fixture, path, process, sequence, 'keyup', code='KeyX')
    seat.key(45, 1)
    pressed = input_event(fixture, path, process, released['seq'], 'keydown', code='KeyX', repeat=False)
    input_event(fixture, path, process, pressed['seq'], 'keydown', code='KeyX', repeat=True)
    # Real compositor blur, not a page blur() call. Repeat must not survive it.
    before_request = max(r['seq'] for r in fixture.events(path))
    sway_command(env, 'workspace alloy-input-blur')
    blur = input_event(fixture, path, process, before_request, 'window-blur')
    time.sleep(.45)
    seat.key(45, 0)
    sway_command(env, 'workspace 1')
    time.sleep(.45)
    return before_request, blur['seq']


def check_clipboard(seat, clipboard, fixture, path, process):
    failures = []
    clipboard.put(b'native clipboard before Ctrl+C')
    seat.chord(30)  # Ctrl+A
    seat.chord(46)  # Ctrl+C
    copy = wait(lambda: next((r for r in fixture.events(path) if r['type'] == 'copy'
                              and r['trusted'] and r['target'] == 'letters'), None),
                process, seconds=5)
    expected = copy['value'].encode('utf-8')
    assert expected and (copy['start'], copy['end']) == (0, len(copy['value']))
    try:
        wait(lambda: clipboard.get() == expected, process, seconds=3)
        (fixture.evidence / 'copied.utf8').write_bytes(expected)
    except TimeoutError:
        failures.append('clipboard-copy-bytes')

    # An independent native owner replaces the copied data. This cannot pass
    # by merely echoing the previously copied bytes from an in-app cache.
    pasted = 'Native: caf\u00e9 \u20ac \U0001f680'
    clipboard.put(pasted.encode('utf-8'))
    seat.chord(30)  # Ctrl+A
    seat.chord(47)  # Ctrl+V
    try:
        row = wait(lambda: next((r for r in fixture.events(path) if r['seq'] > copy['seq']
                   and r['type'] == 'input' and r['inputType'] == 'insertFromPaste'
                   and r['trusted'] and r['target'] == 'letters' and r['value'] == pasted), None),
                   process, seconds=5)
        (fixture.evidence / 'pasted.utf8').write_bytes(row['value'].encode('utf-8'))
    except TimeoutError:
        failures.append('clipboard-paste-bytes')
    return failures


def check_clipboard_confirmation(text):
    """An offer is reported after the server processes publication, not accepts it."""
    if re.search(r'"event":"clipboard-write-result"[^\n]*"outcome":"accepted"', text):
        return 'clipboard-offer-mislabeled-as-accepted'
    sent = re.search(r'wl_data_device[@#]\d+\.set_selection\([^\n]+', text)
    if not sent:
        return 'clipboard-selection-not-sent'
    tail = text[sent.end():]
    # No running presentation or input command issues a display sync here.
    synced = re.search(r'wl_display[@#]\d+\.sync\(new id wl_callback[@#](\d+)\)', tail)
    if not synced:
        return 'clipboard-selection-missing-sync'
    done = re.search(r'wl_callback[@#]' + synced[1] + r'\.done\(', tail[synced.end():])
    if not done:
        return 'clipboard-selection-missing-done'
    offered = re.search(r'"event":"clipboard-write-result"[^\n]*"outcome":"offered"', tail)
    if not offered or offered.start() <= synced.end() + done.start():
        return 'clipboard-offer-without-sync'
    return None


def wait_for_source_destroy(client, fixture, fault):
    pattern = rb'wl_data_source[@#]' + str(fault.selection).encode() + rb'\.destroy\('
    deadline = time.monotonic() + 5
    while not re.search(pattern, (fixture.evidence / 'consumer.log').read_bytes()):
        client.pump()
        assert time.monotonic() < deadline, 'retired clipboard source kept its desktop lease'


def cancel_racing_clipboard_commit(client, fixture, fault, after, guest_out):
    from guest_stream_probe import stopped_control

    if fault.mode == 'cancel-before-commit':
        deadline = time.monotonic() + 5
        while 'publish-sync-done' not in fault.received:
            assert time.monotonic() < deadline, fault.received
            client.pump(.05)
        # The fixture has captured sync.done but has not delivered it. Hold
        # native commit until the app has processed sync.done then cancelled.
        with stopped_control(client, guest_out):
            fault.release.set()
            wait_for_source_destroy(client, fixture, fault)
        expected = 'rejected:denied'
    else:
        result = client.wait('clipboard-write-result', after=after, timeout=10)
        assert result['outcome'] == 'offered', result
        fault.release.set()
        wait_for_source_destroy(client, fixture, fault)
        expected = 'offered'
    result = client.wait('clipboard-write-result', after=after, timeout=10)
    assert fault.received[:4] == ['set-selection', 'publish-sync', 'publish-sync-done', 'cancelled']
    assert result['outcome'] == expected, result


def check_clipboard_fault(seat, ready, clipboard, fixture, path, client, fault, target, guest_out):
    old = b'clipboard before uncommitted write'
    after = len(client.events)

    def copy():
        clipboard.put(old)
        x, y, width, height = ready['field']
        vw, vh = ready['size']
        seat.point((x + width * .85) * 960 / vw, (y + height / 2) * 540 / vh)
        seat.button(1)
        seat.button(0)
        seat.chord(30)
        seat.chord(46)
        wait(lambda: any(row['type'] == 'copy' and row['trusted'] and row['target'] == 'letters'
                         for row in fixture.events(path)), client.process, seconds=5)

    # The Wayland trace shares the app's stdout pipe with verdicts. Drain
    # it during input, as in the success lane, or the app can block mid-key.
    with ThreadPoolExecutor(max_workers=1) as input_worker:
        action = input_worker.submit(copy)
        while not action.done():
            client.pump()
        action.result()

    if fault.mode == 'retire':
        deadline = time.monotonic() + 5
        while True:
            assert not any(v['event'] == 'clipboard-write-result' and v['outcome'] == 'offered'
                           for v in client.events[after:]), 'clipboard offered before owner could retire'
            if 'publish-sync-done' in fault.received:
                break
            assert time.monotonic() < deadline, fault.received
            client.pump()
        # A separate desktop client sees the real forwarded selection and
        # opens the pipe while the publisher has not received sync.done.
        with ThreadPoolExecutor(max_workers=1) as reader:
            paste = reader.submit(clipboard.get)
            deadline = time.monotonic() + 3
            while 'source-send' not in fault.received:
                assert time.monotonic() < deadline, ('reader never got the forwarded offer', fault.received)
                client.pump(.05)
            old_document = max(v.get('document', 0) for v in client.events)
            navigation = client.command('navigate ' + target.rsplit('/', 1)[0] + '/de', 'navigate-queued')
            assert navigation['ok'], navigation
            client.wait('load', lambda row: row['request'] == navigation['request'] and
                        row['document'] > old_document and row['status'] == 200, timeout=10)
            fault.release.set()
            while not paste.done():
                client.pump(.05)
            received = paste.result()
            assert received == b'', ('retired clipboard leaked bytes', received)
        wait_for_source_destroy(client, fixture, fault)
        return []
    elif fault.mode in ('cancel-before-commit', 'cancel-after-commit'):
        cancel_racing_clipboard_commit(client, fixture, fault, after, guest_out)
    elif fault.mode == 'ignore':
        # Model a compositor that ignores set_selection (e.g. stale serial)
        # without sending cancelled. Processing must not be called acceptance.
        result = client.wait('clipboard-write-result', after=after, timeout=10)
        assert fault.received[:3] == ['set-selection', 'publish-sync', 'publish-sync-done'], fault.received
        assert result['outcome'] == 'offered', ('clipboard offer mislabeled', result)
    else:
        result = client.wait('clipboard-write-result', after=after, timeout=10)
        assert result['outcome'] == 'rejected:denied', ('unaccepted desktop write reported success', result)
        if fault.mode == 'cancel':
            assert fault.received[:2] == ['set-selection', 'cancelled'], fault.received
        else:
            assert fault.received == ['data-device-manager-omitted'], fault.received
    assert clipboard.get() == old, 'fault fixture changed clipboard bytes'
    return []


def sway_command(env, command):
    value = json.loads(subprocess.check_output(['swaymsg', '-r', command], env=env, timeout=10))
    assert all(row['success'] for row in value), value


def events_after(fixture, path, sequence):
    return [row for row in fixture.events(path) if row['seq'] > sequence and row.get('trusted')]


def input_event(fixture, path, case, sequence, kind, **fields):
    return wait(lambda: next((row for row in events_after(fixture, path, sequence)
                              if row['type'] == kind and all(row.get(key) == value
                              for key, value in fields.items())), None), case)


def await_input_target(seat, fixture, path, case, sequence, x, y):
    def moved():
        seat.point(x, y)
        seat.point(x + 2, y)
        return any(row['type'] == 'pointermove' for row in events_after(fixture, path, sequence))

    wait(moved, case)


def check_click_counts(seat, ready, fixture, path, case):
    x, y, width, height = ready['field']
    vw, vh = ready['size']
    seat.point((x + width / 2) * 960 / vw, (y + height / 2) * 540 / vh)
    sequence = max(r['seq'] for r in fixture.events(path))
    seat.button(1, 0, 1, 0)
    wait(lambda: sum(r['type'] == 'click' for r in events_after(fixture, path, sequence)) >= 2, case)
    # A following trusted keyup is a renderer ordering barrier for the clicks.
    seat.key(59, 1)
    seat.key(59, 0)
    input_event(fixture, path, case, sequence, 'keyup', code='F1')
    rows = events_after(fixture, path, sequence)
    return ([r['detail'] for r in rows if r['type'] == 'click'] == [1, 2] and
            [r['detail'] for r in rows if r['type'] == 'dblclick'] == [2])


def check_held_key(seat, fixture, path, case, change, *, code=17, physical='KeyW'):
    sequence = max(r['seq'] for r in fixture.events(path))
    seat.key(code, 1)
    held = input_event(fixture, path, case, sequence, 'keydown', code=physical, repeat=False)
    change(held)
    seat.key(code, 0)
    seat.key(59, 1)
    seat.key(59, 0)
    barrier = input_event(fixture, path, case, held['seq'], 'keyup', code='F1')
    return [r['key'] for r in events_after(fixture, path, held['seq'])
            if r['seq'] < barrier['seq'] and r['type'] == 'keyup' and r['code'] == physical] == [held['key']]


def regular_retirement(seat, ready, env, fixture, path, case):
    # The regular adapter retires the presented target when the toplevel owner
    # asks for a different view size, even while Wayland still owns the grab.
    x, y, width, height = ready['field']
    vw, vh = ready['size']
    px, py = (x + width / 2) * 960 / vw, (y + height / 2) * 540 / vh
    seat.point(px, py)
    sequence = max(r['seq'] for r in fixture.events(path))
    seat.button(1)
    seat.point(px + 2, py)
    held = wait(lambda: next((r for r in fixture.events(path) if r['type'] == 'gotpointercapture'
                             and r['target'] == 'letters' and r['seq'] > sequence), None), case)
    def resize(_):
        sway_command(env, '[app_id="alloy-m4-reference"] floating enable, resize set 850 480')
        resized = wait(lambda: next((r for r in fixture.events(path) if r['type'] == 'resized' and
                                     r['seq'] > held['seq'] and r['size'] == [1700, 960]), None), case)
        await_input_target(seat, fixture, path, case, resized['seq'], 500, 200)

    balanced = check_held_key(seat, fixture, path, case, resize)
    time.sleep(.4)
    seat.point(px + 3, py)
    seat.button(0)
    seat.point(px + 4, py)
    rows = [r for r in fixture.events(path) if r['seq'] > held['seq']]
    assert not any(r['type'] == 'pointerup' for r in rows), rows
    assert any(r['type'] == 'pointermove' and r['buttons'] == 0 for r in rows), rows
    assert sum(r['type'] == 'lostpointercapture' for r in rows) <= 1, rows
    return balanced


def run_layout(bundle, guest_out, regular, fixture_path, output, layout, fault_mode=None):
    # Wayland and Sway IPC use sockaddr_un. Evidence directory names must not
    # affect whether the compositor can bind its sockets.
    with TemporaryDirectory(prefix='si-', dir=os.environ['TMPDIR']) as runtime:
        return run_layout_in(bundle, guest_out, regular, fixture_path, output,
                             layout, Path(runtime), fault_mode)


def run_layout_in(bundle, guest_out, regular, fixture_path, output, layout, runtime, fault_mode):
    output.mkdir()
    config = output / 'sway.conf'
    config.write_text('xwayland disable\noutput * mode 960x540\ndefault_border none\n')
    env = dict(os.environ, XDG_RUNTIME_DIR=str(runtime), WLR_BACKENDS='headless',
               WLR_HEADLESS_OUTPUTS='1', WLR_RENDERER='pixman', WLR_LIBINPUT_NO_DEVICES='1',
               XKB_DEFAULT_LAYOUT=layout)
    for key in ('DISPLAY', 'WAYLAND_DISPLAY', 'SWAYSOCK'):
        env.pop(key, None)
    fixture = Fixture(fixture_path, output)
    path = '/' + layout
    with ExitStack() as stack:
        if bundle or guest_out:
            audio = AudioService(output / 'pulse', env, runtime / 'pulse.sock')
            stack.callback(audio.close)
            env['PULSE_SERVER'] = audio.server
        log = stack.enter_context((output / 'sway.log').open('wb'))
        sway = subprocess.Popen(['sway', '--config', str(config)], env=env,
                                stdout=log, stderr=subprocess.STDOUT)
        stack.callback(stop, sway)
        sock = wait(lambda: next((p for p in runtime.glob('wayland-*') if p.is_socket()), None), sway)
        env['WAYLAND_DISPLAY'] = sock.name
        env['SWAYSOCK'] = str(wait(lambda: next(runtime.glob('sway-ipc*.sock'), None), sway))
        if regular:
            x11_display(stack, env, output)
        clipboard = NativeClipboard(stack, env, output, x11=bool(regular))
        seat = stack.enter_context(VirtualSeat(sock))
        seat.keyboard(layout)
        server = stack.enter_context(http.server.ThreadingHTTPServer(('127.0.0.1', 0),
                                                                     partial(Handler, fixture)))
        threading.Thread(target=server.serve_forever, daemon=True).start()
        stack.callback(server.shutdown)
        log = stack.enter_context((output / 'app.log').open('wb'))
        target = f'http://127.0.0.1:{server.server_port}{path}'
        env['WAYLAND_DEBUG'] = 'client'
        if bundle or guest_out:
            sinks = subprocess.check_output(['pactl', '--format=json', 'list', 'sinks'], env=env, timeout=10)
            sink = next(s for s in json.loads(sinks) if s['name'] == 'alloy_app')
            fault = stack.enter_context(SelectionFixture(sock, fault_mode)) if fault_mode else None
            display = fault.path if fault else sock
            if fault:
                stack.callback(lambda: (output / 'selection-fault.json').write_text(json.dumps({
                    'events': fault.received, 'failure': repr(fault.failure),
                }) + '\n'))
            hw = dict(audio_server=audio.server, sink=sink, wayland_socket=str(display),
                      wayland_display=display.name, xdg_runtime_dir=str(runtime))
            if bundle:
                bundled_run = BundleInteractiveRun(bundle, env, hw, target)
                command = bundled_run.command
            else:
                app_private = output / 'app-private'
                app_private.mkdir(mode=0o700)
                guest_env = environment(app_private, guest_out, hw)
                guest_env['WAYLAND_DEBUG'] = 'client'
                client = MediaClient(guest_out, output, guest_env, ['--wayland-window'],
                                     ScratchTracker(os.getpid()), interactive=True)
                stack.callback(client.close)
                prepared = client.wait('prepared')
                assert prepared['protection'] == 'data-writes-denied' and prepared['media'], prepared
                client.wait('configured', lambda row: row['generation'] >= 2)
                client.wait('audio-state', lambda row: row['state'] == 'configured')
                client.wait('clock', lambda row: row['generation'] > 0)
                client.command(f'interactive url {output}/guest-display', 'interactive-ready',
                               lambda row: row['ok'])
                client.command('navigate ' + target, 'navigate-queued', lambda row: row['ok'])
                command = None
        else:
            env['LD_LIBRARY_PATH'] = str(regular.parent)
            fixture.console = output / 'page-console.log'
            local = output / (layout + '.html')
            local.write_bytes(fixture.page)
            target = local.as_uri()
            command = [str(regular), target, str(output), '--ozone-platform=x11', '--disable-gpu']
        if command:
            case = subprocess.Popen(command, env=bundled_run.env if bundle else env,
                                    stdout=log, stderr=subprocess.STDOUT)
            stack.callback(stop, case, signal.SIGINT)
        else:
            case = client.process
            client.wait('window-created')
        ready = wait(lambda: next((r for r in fixture.events(path) if r['type'] == 'ready'), None), case)
        if bundle:
            app_log = bundled_run.result() / 'consumer.log'
        elif regular:
            app_log = output / 'app.log'
        else:
            app_log = output / 'consumer.log'
        wait(lambda: b'"event":"window-created"' in app_log.read_bytes(), case)
        time.sleep(.6)
        if fault_mode:
            clipboard_failures = check_clipboard_fault(seat, ready, clipboard, fixture, path,
                                                       client, fault, target, guest_out)
        elif guest_out:
            initial = client.wait('configured', lambda row: [row['width'], row['height']] == ready['size'])
            with ThreadPoolExecutor(max_workers=1) as input_worker:
                action = input_worker.submit(perform, seat, ready, layout, env, fixture, path, case, clipboard)
                while not action.done():
                    client.pump()
                    client.events.clear()
                clipboard_failures, blur_window = action.result()
        else:
            clipboard_failures, blur_window = perform(seat, ready, layout, env, fixture, path, case, clipboard)
        parity_failures = check_input(fixture.events(path), layout, blur_window=blur_window) if not fault_mode else []
        if not fault_mode and not check_click_counts(seat, ready, fixture, path, case):
            parity_failures.append('click-counts')
        if regular:
            # The physical key (Y) translates differently in the two maps.
            if not check_held_key(seat, fixture, path, case,
                                  lambda _: seat.keyboard('de' if layout == 'us' else 'us'),
                                  code=21, physical='KeyY'):
                parity_failures.append('keymap-held-key')
            if not regular_retirement(seat, ready, env, fixture, path, case):
                parity_failures.append('regular-retirement-held-key')
        elif guest_out and not fault_mode:
            def resize_guest(held):
                after = len(client.events)
                size = [800, 450]
                sway_command(env, f'[app_id="alloy-m4-reference"] floating enable, resize set {size[0]} {size[1]}')
                client.wait('configured', lambda r: r['generation'] > initial['generation'] and
                            [r['width'], r['height']] == size, after=after)
                resized = wait(lambda: next((r for r in fixture.events(path) if r['seq'] > held['seq'] and
                                      r['type'] == 'resized' and r['size'] == size), None), case)
                await_input_target(seat, fixture, path, case, resized['seq'], 500, 200)

            if not check_held_key(seat, fixture, path, case, resize_guest):
                parity_failures.append('guest-resize-held-key')
        if fault_mode:
            fault.closing.set()
        subprocess.run(['swaymsg', '[app_id="alloy-m4-reference"]', 'kill'],
                       env=env, check=True, timeout=10, stdout=log)
        if guest_out:
            client.wait('window-closed')
            client.finish()
            if fault_mode:
                outcomes = [row['outcome'] for row in client.events if row['event'] == 'clipboard-write-result']
                assert 'accepted' not in outcomes, ('clipboard offer mislabeled', outcomes)
                if fault_mode in ('ignore', 'cancel-after-commit'):
                    assert outcomes == ['offered'], outcomes
                elif fault_mode == 'retire':
                    assert 'offered' not in outcomes, ('retired write reported offered', outcomes)
                else:
                    assert outcomes == ['rejected:denied'], outcomes
            if fault_mode in (None, 'ignore'):
                if failure := check_clipboard_confirmation(app_log.read_text(errors='replace')):
                    clipboard_failures.append(failure)
        else:
            assert case.wait(20) == 0
        if bundle:
            for name in ('consumer.log', 'summary.json'):
                (output / name).write_bytes((result / name).read_bytes())
        fixture.reports.check()
        return parity_failures + clipboard_failures


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--bundle', type=Path)
    mode.add_argument('--guest-out', type=Path)
    mode.add_argument('--regular', type=Path)
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--expected-hostname', help='Require an exact hostname instead of build-guest admission')
    parser.add_argument('--fixture', type=Path, help='serve a candidate page without replacing the bundle')
    parser.add_argument('--selection-fault', choices=('cancel', 'ignore', 'missing-device', 'retire',
                                                      'cancel-before-commit', 'cancel-after-commit'))
    args = parser.parse_args()
    if args.selection_fault and not args.guest_out:
        parser.error('--selection-fault requires --guest-out')
    assert is_build_host(args.expected_hostname), 'run only on the assigned host or an approved build guest'
    repo = Path(__file__).resolve().parents[1]
    work = workspace_path(repo)
    assert os.environ['TMPDIR'] == str(temp_path(work))
    bundle = args.bundle.resolve() if args.bundle else None
    guest_out = args.guest_out.resolve() if args.guest_out else None
    regular = args.regular.resolve() if args.regular else None
    if guest_out is not None:
        validate_output(work, guest_out, repo)
    args.evidence.mkdir()
    fixture = args.fixture or (bundle / 'fixtures/interactive.html' if bundle else
                               Path(__file__).parent / 'guest_test_support/media/interactive.html')
    layouts = ('us',) if args.selection_fault else ('us', 'de')
    verdict = {layout: run_layout(bundle, guest_out, regular, fixture, args.evidence.resolve() / layout,
                                  layout, args.selection_fault) for layout in layouts}
    (args.evidence / 'verdict.json').write_text(json.dumps(verdict, indent=2) + '\n')
    print(json.dumps(verdict))
    if not any(verdict.values()):
        print('GUEST_NATIVE_INPUT_PASS', flush=True)
    return int(any(verdict.values()))


if __name__ == '__main__':
    sys.exit(main())
