#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Prove the guest receives neither app desktop handles nor display configuration."""
import argparse
from contextlib import ExitStack
import http.server
import json
import os
from pathlib import Path
import socket
import tempfile
import threading
import time

from guest_test_support.media.client import Client
from guest_test_support.desktop_isolation import DesktopIsolation


class Page(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        self.send_response(200)
        self.send_header('Content-Type', 'text/html')
        self.end_headers()
        self.wfile.write(b'<!doctype html><title>B1 picture</title><body style="background:#123456">B1</body>')

    def log_message(self, *_):
        pass


def probe(out, evidence, node, unusable):
    if node and not unusable:
        assert not os.path.lexists(node), f'refusal case requires an absent render node: {node}'
    if unusable:
        assert node and Path(node).is_char_device(), f'not an existing DRM device: {node}'
    with ExitStack() as stack:
        root = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix='b1-')))
        isolation = stack.enter_context(DesktopIsolation())
        app, fds = isolation.poison(root)
        client = Client(out, evidence, arguments=(['--gpu-adapter', node] if node else []),
                        launch_environment=app, pass_fds=fds)
        stack.callback(client.dispose)
        isolation.check_app(client.process.pid)
        server = stack.enter_context(http.server.ThreadingHTTPServer(('127.0.0.1', 0), Page))
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        stack.callback(worker.join)
        stack.callback(server.shutdown)
        deadline = time.monotonic() + 30
        navigated = False
        while not any(v['event'] == 'frame' and v['document'] > 0 for v in client.events):
            isolation.check_listeners()
            if not navigated and any(v['event'] == 'configured' and v['generation'] >= 2 for v in client.events):
                client.send(f'navigate http://127.0.0.1:{server.server_port}/')
                navigated = True
            assert time.monotonic() < deadline, client.events[-10:]
            client.pump(.1)
        prepared = client.wait('prepared')
        assert prepared['protection'] == 'data-writes-denied', prepared
        limits = json.loads(prepared['limits'])
        refusal = limits['gpu_pictures']
        if unusable:
            # The node can fail to open after the grant (e.g. DAC), or open
            # without supporting the allocator. Neither may publish GPU.
            assert refusal in ('GPU pictures unavailable: selected render node unavailable',
                               'GPU pictures unavailable: display-less allocator or capture failed'), prepared
        else:
            assert refusal == ('GPU pictures unavailable: selected render node unavailable' if node else
                               'GPU pictures not requested'), prepared
        assert limits.get('requested_render_node') == node, prepared
        if unusable:
            assert limits['render_device_exception'].startswith(node + ' WRITE_FILE;'), prepared
        else:
            assert 'render_device_exception' not in limits, prepared
        assert prepared['gpu_pictures'] is False and prepared['media'], prepared
        assert client.wait('load', lambda v: v['status'] == 200)
        assert client.wait('frame', lambda v: v['document'] > 0)['gpu'] is False
        owned = isolation.check_guest(client.process.pid, out)
        client.finish()
        owned.exited()
        (evidence / 'receipt.json').write_text(json.dumps(dict(prepared=prepared, roles=owned.members), indent=2) + '\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--render-node', default='/dev/dri/renderD255',
                        help='absent render node for the explicit GPU-refusal case')
    parser.add_argument('--cpu', action='store_true', help='request no GPU at all')
    parser.add_argument('--unusable', action='store_true', help='node exists but cannot allocate native pixmaps')
    args = parser.parse_args()
    assert socket.gethostname() == 'alloy-gm-m4', 'run only on the assigned cloud guest'
    assert not (args.cpu and args.unusable)
    probe(args.out.resolve(), args.evidence, None if args.cpu else args.render_node, args.unusable)
    print('GUEST_DESKTOP_ISOLATION_PASS')


if __name__ == '__main__':
    main()
