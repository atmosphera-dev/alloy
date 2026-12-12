#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Prove the explicit developmental route with actual Landlock unavailable."""
import argparse
import http.server
import json
from pathlib import Path
import subprocess
import threading

from guest_test_support.display import environment
from guest_test_support.session import Client, OwnedProcesses, descendants
from workspace import validate_output, workspace_path

REPO = Path(__file__).resolve().parents[1]
WORK = workspace_path(REPO)


class Page(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        self.server.hits += 1
        if self.path == '/developmental-worker.js':
            body = b'postMessage("DEVELOPMENTAL_OK"); setInterval(() => {}, 1000);'
            content_type = 'application/javascript'
        else:
            # Chromium can keep the zygote title after forking. Wait for a
            # process-owned Blink worker before taking the original census.
            body = b'''<!doctype html><script>
const worker = new Worker('/developmental-worker.js');
worker.onmessage = event => { document.title = event.data; };
</script>'''
            content_type = 'text/html'
        self.send_response(200)
        self.send_header('Content-Type', content_type)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--evidence', type=Path, required=True)
    args = parser.parse_args()
    out, root = args.out.absolute(), args.evidence.absolute()
    validate_output(WORK, out, REPO)
    assert root.resolve() == root and root.is_relative_to(WORK)
    root.mkdir(parents=True, exist_ok=False)
    launcher = root/'deny-landlock'
    with (root/'compile.log').open('x') as log:
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                        str(REPO/'tools/guest_test_support/deny_landlock.c'), '-o', str(launcher)],
                       stdout=log, stderr=subprocess.STDOUT, check=True)
    rows = []
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Page)
    server.hits = 0
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        with Client(out, root/'explicit', launch_prefix=[str(launcher)]) as client:
            client.send('start guest manual memory unavailable 1 -')
            state = client.wait('guest', 'state', lambda v: v['state'] in ('PREPARED', 'FAILED'))
            assert state['state'] == 'PREPARED', state
            prepared = client.wait('guest', 'prepared')
            assert prepared['filesystem'] == 'unavailable', prepared
            assert prepared['scratch'] == 'verified-tmpfs', prepared
            sandbox = json.loads(prepared['sandbox'])
            assert sandbox['route'] == 'userns', sandbox
            assert sandbox['browser']['no_new_privs'], sandbox
            assert sandbox['renderer']['no_new_privs'] and sandbox['renderer']['seccomp'] == 2, sandbox
            assert 'filesystem-writes-not-denied' in prepared['limits'], prepared
            assert not any(v.get('state') == 'ACTIVE' for v in client.events)
            client.send(f'create guest http://127.0.0.1:{server.server_port}/')
            assert not client.wait('guest', 'create-queued')['ok']
            assert server.hits == 0
            client.send('accept guest')
            client.active()
            client.page(f'http://127.0.0.1:{server.server_port}/', 'DEVELOPMENTAL_OK')
            assert server.hits > 0
            processes = OwnedProcesses(client.process.pid, out)
            try:
                assert {'supervisor', 'browser', 'renderer'} <= {p['role'] for p in processes.members}, processes.members
                client.send('close guest')
                client.closed()
                processes.exited()
            finally:
                processes.close()
            client.finish()
            assert not descendants(client.process.pid)
            rows.append(dict(case='explicit-pair-prepared-accept-page-and-teardown', prepared=prepared))
        # A marker in the embedding app's ambient environment cannot opt in.
        ambient = environment(root/'ambient', out)
        ambient['ALLOY_GUEST_DEVELOPMENTAL_UNAVAILABLE'] = '1'
        for required in ('unavailable', 'named-writers-only', 'data-writes-denied', 'read-only-view'):
            with Client(out, root/required, launch_prefix=[str(launcher)], launch_environment=ambient) as client:
                client.send(f'start guest manual memory {required} 0 -')
                client.closed(reason='failed')
                assert not any(v['event'] == 'prepared' or v.get('state') == 'ACTIVE' for v in client.events)
                client.finish()
                rows.append(dict(case='missing-opt-in-refuses-'+required, ambient_marker_ignored=True))
        for required in ('named-writers-only', 'data-writes-denied', 'read-only-view'):
            client = Client(out, root/('invalid-'+required), launch_prefix=[str(launcher)])
            try:
                client.send(f'start guest manual memory {required} 1 -')
                client.wait('guest', 'start-failed')
                assert client.process.wait(timeout=30) == 1
                assert not descendants(client.process.pid)
                rows.append(dict(case='invalid-opt-in-pair-refuses-'+required))
            finally:
                client.abort()
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=5)
    (root/'result.json').write_text(json.dumps(rows, indent=2)+'\n')
    print('GUEST_DEVELOPMENTAL_ROUTE_PASS', len(rows), flush=True)


if __name__ == '__main__':
    main()
