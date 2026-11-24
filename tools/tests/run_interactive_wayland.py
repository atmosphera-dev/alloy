#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Exercise the bundled interactive runner on gm-m4's private virtual output."""
import argparse
import functools
import http.server
import json
import os
from pathlib import Path
import signal
import socket
import struct
import subprocess
import sys
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from guest_test_support.media.devices import AudioService


def wait_for(observe, timeout=35, process=None):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = observe()
        if value:
            return value
        if process is not None and process.poll() is not None:
            raise RuntimeError(f'Test process exited: {process.returncode}')
        time.sleep(.12)
    raise RuntimeError('Timed out waiting for the rendered or reported state')


def keep_virtual_pointer(path):
    """Keep a synthetic pointer on the seat across the short wlrctl calls."""
    connection = socket.socket(socket.AF_UNIX)
    connection.settimeout(10)
    connection.connect(str(path))
    def send(oid, op, data):
        connection.sendall(struct.pack('=II', oid, ((8 + len(data)) << 16) | op) + data)
    def messages(until):
        with connection.makefile('rb', buffering=0) as stream:
            def read(size):
                result = b''
                while len(result) < size:
                    data = stream.read(size - len(result))
                    if not data:
                        raise RuntimeError('Compositor closed the virtual pointer connection')
                    result += data
                return result

            while True:
                oid, header = struct.unpack('=II', read(8))
                data = read((header >> 16) - 8)
                if oid == until:
                    return
                if oid == 1 and (header & 0xffff) == 0:
                    raise RuntimeError(f'Compositor refused the virtual pointer: {data!r}')
                yield oid, header & 0xffff, data
    send(1, 1, struct.pack('=I', 2))  # wl_display.get_registry
    send(1, 0, struct.pack('=I', 3))  # wl_display.sync
    interface = b'zwlr_virtual_pointer_manager_v1\0'
    manager = None
    for oid, op, data in messages(3):
        if oid == 2 and op == 0:  # wl_registry.global
            name, size = struct.unpack_from('=II', data)
            if data[8:8 + size] == interface:
                manager = name
    assert manager is not None
    padded = interface + b'\0' * (-len(interface) % 4)
    send(2, 0, struct.pack('=II', manager, len(interface)) + padded + struct.pack('=II', 1, 4))
    send(4, 0, struct.pack('=II', 0, 5))  # create_virtual_pointer (default seat)
    send(1, 0, struct.pack('=I', 6))
    list(messages(6))
    return connection


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bundle', type=Path, required=True)
    parser.add_argument('--evidence', type=Path, required=True)
    args = parser.parse_args()
    assert socket.gethostname() == 'alloy-gm-m4'
    assert os.environ['TMPDIR'] == '/home/builder/work/tmp'
    work = Path('/home/builder/work/alloy')
    bundle, root = args.bundle.resolve(), args.evidence.resolve()
    assert bundle.is_relative_to(work) and root.is_relative_to(work)
    root.mkdir()
    runtime = root / 'wayland'
    runtime.mkdir(mode=0o700)
    config = root / 'sway.conf'
    config.write_text('xwayland disable\noutput * mode 960x540\ndefault_border none\n'
                      'seat seat0 fallback true\n')
    env = dict(os.environ, XDG_RUNTIME_DIR=str(runtime), WLR_BACKENDS='headless',
               WLR_HEADLESS_OUTPUTS='1', WLR_RENDERER='pixman', WLR_LIBINPUT_NO_DEVICES='1')
    env.pop('DISPLAY', None)
    env.pop('WAYLAND_DISPLAY', None)
    audio = AudioService(root / 'pulse', env)
    env['PULSE_SERVER'] = audio.server
    compositor = server = pointer = None
    case = None
    synthetic_site = root / 'web'
    synthetic_site.mkdir()
    (synthetic_site / 'index.html').write_text('''<!doctype html><style>
      body {background: #fff; color: #123; font: 72px sans-serif; padding: 104px;}
      .pressed {background: #2c8f88;} </style><h1>Alternate web page</h1>
      <p>Click anywhere to change the background.</p><script>
      document.onpointerdown = () => document.body.classList.toggle('pressed');
      </script>''')
    try:
        with (root / 'sway.log').open('wb') as log:
            compositor = subprocess.Popen(['sway', '--config', str(config)], env=env, stdout=log, stderr=subprocess.STDOUT)
        socket_file = wait_for(lambda: next((p for p in runtime.glob('wayland-*') if p.is_socket()), None),
                               process=compositor)
        env['WAYLAND_DISPLAY'] = socket_file.name
        pointer = keep_virtual_pointer(socket_file)
        env['SWAYSOCK'] = str(wait_for(lambda: next(runtime.glob('sway-ipc*.sock'), None), process=compositor))
        sink = next(v for v in json.loads(subprocess.check_output(['pactl', '--format=json', 'list', 'sinks'],
                   env=env, timeout=10)) if v['name'] == 'alloy_app')
        hardware = dict(gpu_node=None, audio_server=audio.server, sink=sink, wayland_socket=str(socket_file),
                        wayland_display=socket_file.name, xdg_runtime_dir=str(runtime))
        # The guest has no Ark GPU or physical ALSA sink. Substitute only device
        # discovery in the test process, not the protected app, native input,
        # playback path, presentation feedback, or runner lifecycle.
        script = ('import json,sys; import ark_media_test as r; '
                  'r.preflight=lambda *a,**k: json.loads(sys.argv[1]); '
                  'raise SystemExit(r.main(sys.argv[2:]))')
        env['PYTHONPATH'] = str(bundle / 'support')

        def run(*values, **kwargs):
            return subprocess.run(values, env=env, check=True, timeout=12, **kwargs)

        def point(x, y):
            run('wlrctl', 'pointer', 'move', '-4096', '-4096')
            run('wlrctl', 'pointer', 'move', str(x), str(y))

        def click(x, y):
            point(x, y)
            run('wlrctl', 'pointer', 'click')

        def capture(name):
            path = root / f'{name}.png'
            run('grim', '-t', 'png', str(path))
            return path

        def pixel(name, x, y):
            return run('ffmpeg', '-loglevel', 'error', '-i', str(capture(name)),
                       '-vf', f'crop=1:1:{x}:{y}', '-pix_fmt', 'rgb24', '-f', 'rawvideo', '-',
                       capture_output=True).stdout

        def text(name):
            value = run('tesseract', str(capture(name)), 'stdout', '--psm', '11', capture_output=True, text=True).stdout
            (root / f'{name}.txt').write_text(value)
            return ' '.join(value.lower().split())

        server = http.server.ThreadingHTTPServer(('127.0.0.1', 0),
            functools.partial(http.server.SimpleHTTPRequestHandler, directory=synthetic_site))
        server_thread = threading.Thread(target=server.serve_forever, daemon=True)
        server_thread.start()
        for mode in ('default', 'custom'):
            previous = set((bundle / 'results').glob('*'))
            url = [] if mode == 'default' else [f'http://127.0.0.1:{server.server_port}/']
            with (root / f'{mode}.log').open('wb') as log:
                case = subprocess.Popen([sys.executable, '-c', script, json.dumps(hardware), '--bundle',
                    str(bundle), '--interactive', *url], env=env, stdout=log, stderr=subprocess.STDOUT)
            run('wlrctl', 'toplevel', 'waitfor', 'app_id:alloy-m4-reference')
            result, = set((bundle / 'results').glob('*')) - previous

            def measured(count):
                # A stale HUD in a preceding screenshot cannot satisfy a new press.
                rows = (result / 'consumer.log').read_bytes().splitlines()
                return (sum(b'"event":"click-started"' in line for line in rows) == count and
                        sum(b'"event":"click-timing"' in line for line in rows) == count)

            label = 'alloy click feel' if mode == 'default' else 'alternate web page'
            wait_for(lambda: label in text(f'{mode}-initial'), process=case)
            if mode == 'default':
                click(145, 173)
                wait_for(lambda: '1 click' in text('default-count'), process=case)
                click(538, 173)
                run('wtype', '-s', '500', 'Alloy typing')
                point(925, 515)  # The rendered cursor must not obscure the input glyphs.
                wait_for(lambda: 'alloy typing' in text('default-input'), process=case)
                point(720, 310)
                run('wlrctl', 'pointer', 'scroll', '760', '0')
                wait_for(lambda: 'row 1 ' not in text('default-scroll') and 'row ' in text('default-scroll'), process=case)
                click(318, 317)
                point(925, 515)
                # The final plot sample matches the presented pointerdown marker.
                wait_for(lambda: measured(3) and pixel('default-dot', 318, 317) == bytes.fromhex('147564'), process=case)
            else:
                click(415, 250)
                point(925, 515)
                wait_for(lambda: measured(1) and pixel('custom-clicked', 935, 520) == bytes.fromhex('2c8f88'), process=case)
            run('swaymsg', '[app_id="alloy-m4-reference"]', 'kill', stdout=subprocess.DEVNULL)
            assert case.wait(30) == 0
            case = None
            summary = json.loads((result / 'summary.json').read_text())
            assert summary['ended'] == 'window closed' and summary['last_click_ms'] > 0, summary
            assert summary['clicks'] == (3 if mode == 'default' else 1) and summary['samples'] >= 1, summary
            assert not summary['remaining_pids'] and not summary['ram_leftovers'], summary
            assert not any((bundle / 'tmp').iterdir())
            assert 'status' not in summary and 'passed' not in summary
            assert summary['timing'] == ('measured' if mode == 'default' else 'next-frame-estimate')
            (root / f'{mode}-summary.json').write_text(json.dumps(summary, indent=2) + '\n')
            (root / f'{mode}-consumer.log').write_bytes((result / 'consumer.log').read_bytes())
        print('Interactive: default and supplied URL closed cleanly; native input reached the visible guest page.')
    finally:
        if case and case.poll() is None:
            case.send_signal(signal.SIGINT)
            case.wait(30)
        if server:
            server.shutdown()
            server.server_close()
        if pointer:
            pointer.close()
        if compositor and compositor.poll() is None:
            compositor.terminate()
            compositor.wait(15)
        audio.close()


if __name__ == '__main__':
    main()
