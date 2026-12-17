#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Exercise encrypted app storage alongside two protected guest views."""
import argparse
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import threading
from urllib.parse import parse_qs, urlsplit

from guest_lock_probe import (
    Members, abort_account, assert_no_runtime_entries, disposable_account,
    inventory_equal, protected, role_of, root_inventory, run,
)
from guest_test_support.capture.run_guest_microphone import guest_page
from guest_test_support.sdk_compile import compile_consumer
from guest_test_support.session import Client
from workspace import temp_path, validate_output, workspace_path

REPO = Path(__file__).resolve().parents[1]
WORK = workspace_path(REPO)
FIXTURES = REPO / 'tools/guest_test_support'
FILE_PAGE = """<!doctype html><title>FILE_READY</title>
<input type="file" style="margin:0;position:absolute;top:10px;left:10px">
<script>
document.querySelector('input').addEventListener('change', async event => {
  const file = event.target.files[0];
  document.title = 'FILE:' + file.name + ':' + await file.text();
});
</script>
"""
PAINT = """<style>html { background: %s; }</style><script>
addEventListener('load', () => {
  const point = document.createElement('span');
  point.style.cssText = 'position:absolute;top:200px;width:10px;height:10px';
  document.body.append(point);
  function paint(timestamp) {
    point.style.left = (Math.floor(timestamp) %% 200) + 'px';
    point.style.background = 'white';
    requestAnimationFrame(paint);
  }
  requestAnimationFrame(paint);
});
</script>"""


@contextmanager
def fixture_server():
    mic_page = guest_page((FIXTURES / 'regular_microphone_probe.html').read_text())

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            url = urlsplit(self.path)
            storage = parse_qs(url.query).get('storage', [''])[0]
            color = {'memory': '#ff0000', 'stateless': '#0000ff'}.get(storage)
            pages = {'/files': FILE_PAGE, '/microphone': mic_page}
            if not color or url.path not in pages:
                return self.send_error(404)
            payload = (pages[url.path] + (PAINT % color)).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'text/html; charset=utf-8')
            self.send_header('Cache-Control', 'no-store')
            self.send_header('Content-Length', str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)

        def log_message(self, *_args):
            pass

    with ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            yield f'http://127.0.0.1:{server.server_port}'
        finally:
            server.shutdown()
            thread.join()


def navigate(client, name, url, title_prefix):
    after = len(client.events)
    client.send(f'navigate {name} {url}')
    queued = client.wait(name, 'navigate-queued', after=after)
    loaded = client.wait(name, 'load', lambda row: row['request'] == queued['request'], after=after)
    assert loaded['status'] == 200 and int(loaded['document']) > 0, loaded
    document = loaded['document']
    painted = client.wait(name, 'painted', lambda row: row['document'] == document and row['observed'] == 2,
                          after=after)
    title = client.wait(name, 'title', lambda row: row['document'] == document and
                        row['title'].startswith(title_prefix), after=after)
    return dict(load=loaded, paint=painted, title=title)


def read_record(client, *, expected=False, cancelled=False):
    after = len(client.events)
    client.send('read app')
    row = client.wait('app', 'read', after=after)
    assert row['ok'] == (not cancelled) and row['cancelled'] == cancelled, row
    assert row['expected'] == expected and row['empty'] == (not expected), row
    return row


def app_operation(client, command, event):
    after = len(client.events)
    client.send(command + ' app')
    row = client.wait('app', event, after=after)
    assert row['ok'], row
    return row


def encrypted_inventory(profile):
    # The fixture owns this profile; reading as root observes mode-0700 files
    # without expanding the disposable browser's ownership or launch rights.
    marker_check = r'''
import json, pathlib, sys
root = pathlib.Path(sys.argv[1])
files = sorted(path for path in root.rglob('*') if path.is_file())
headers = []
for path in files:
    assert not path.is_symlink(), path
    data = path.read_bytes()
    assert not any(marker in data for marker in (
        b'combined-site-record.test', b'combined-embedded-record.test',
        b'synthetic-M9-acceptance-key', b'app-selected-bytes')), path
    if data.startswith(b'ALLOY\x01\x01\x00'):
        headers.append(str(path.relative_to(root)))
assert headers, 'No authenticated Alloy root framing'
print(json.dumps(dict(files=len(files), authenticated_roots=headers)))
'''
    return json.loads(run(['sudo', '-n', 'python3', '-c', marker_check, profile],
                          capture_output=True).stdout)


def exercise(client, base, roots, profile):
    assert client.wait('app', 'initialized')['ok']
    # Take the guest baseline before either launch, after the flexible app's
    # normal CEF startup has run native writers such as Fontconfig.
    baseline = root_inventory(roots)
    read_record(client)
    app_operation(client, 'write', 'write')
    snapshots = {}
    outcomes = {}
    previous = set()
    for name in ('memory', 'stateless'):
        client.send(f'start {name}')
        report = client.wait(name, 'prepared')
        protected(report)
        ready = client.wait(name, 'view-ready')
        assert ready['ok'], ready
        client.wait(name, 'configured')
        with Members(client.process.pid) as members:
            current = {row['pid'] for row, _ in members.handles}
            browsers = [row['pid'] for row, _ in members.handles
                        if row['pid'] not in previous and role_of(row) == 'browser']
            assert len(browsers) == 1 and previous <= current, (browsers, previous, current)
            previous.update(current)
            snapshots[name] = browsers[0]
        outcomes[name] = {'protection': report}
    for name in outcomes:
        page = navigate(client, name, f'{base}/files?storage={name}', 'FILE_READY')
        paint = page['paint']
        client.send(f"click {name} {paint['document']} {paint['generation']}")
        selection = client.wait(name, 'file-selection')
        assert selection['mode'] == 'upload', selection
        page['bytes'] = client.wait(name, 'title', lambda row: row['document'] == paint['document'] and
                                   row['title'] == 'FILE:selected.txt:app-selected-bytes')
        outcomes[name]['file'] = page
    for name, answer, mode in (('memory', 'deny', 'consent-denied'), ('stateless', 'allow', 'disconnect')):
        client.send(f'bind {name} {answer}')
        assert client.wait(name, 'bound')['ok']
        capture = navigate(client, name, f'{base}/microphone?storage={name}&mode={mode}',
                           'ALLOY_MIC_RESULT PASS ')
        page = json.loads(capture['title']['title'].removeprefix('ALLOY_MIC_RESULT PASS '))
        if answer == 'deny':
            assert page['rejection'] == 'NotAllowedError', page
        else:
            assert page['track'] == 'live' and len(page['tones']) >= 2, page
        outcomes[name]['capture'] = capture

    read_record(client, expected=True)
    app_operation(client, 'lock', 'locked')
    read_record(client, cancelled=True)
    app_operation(client, 'unlock', 'unlocked')
    read_record(client, expected=True)
    backing = encrypted_inventory(profile)
    inventory_equal(baseline, root_inventory(roots))

    client.send('close memory')
    clean = client.closed('memory')
    read_record(client, expected=True)
    inventory_equal(baseline, root_inventory(roots))

    with Members(client.process.pid) as members:
        browsers = [row['pid'] for row, _ in members.handles if role_of(row) == 'browser']
        assert browsers == [snapshots['stateless']], (browsers, snapshots)
        killed = members.kill('browser')
        crash = client.closed('stateless', 'failed')
        members.exited()
    read_record(client, expected=True)
    inventory_equal(baseline, root_inventory(roots))
    app_operation(client, 'delete', 'deleted')
    read_record(client)
    return dict(guests=outcomes, terminals=[clean, crash], killed=killed,
                encrypted_backing=backing, live_inventory_paths=len(baseline)), baseline


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--evidence', type=Path, required=True)
    args = parser.parse_args()
    out, evidence = args.out.resolve(), args.evidence.resolve()
    validate_output(WORK, out, REPO)
    assert evidence.is_relative_to(WORK) and Path(os.environ['TMPDIR']).resolve() == temp_path(WORK)
    evidence.mkdir(parents=True)
    binary = out / 'alloy_guest_combined_probe'
    support = REPO / 'src/brave/alloy/guest/integration/sdk_files.cc'
    compile_consumer(FIXTURES / 'combined_probe.cc', binary, out, evidence, support=[support])
    with disposable_account(evidence) as (name, home), fixture_server() as base:
        app_storage = evidence / 'app-storage'
        app_storage.mkdir()
        (app_storage / 'tmp').mkdir()
        run(['sudo', '-n', 'chown', '-R', name, app_storage])
        profile = app_storage / 'encrypted'
        roots = [home, Path('/tmp'), Path('/var/tmp')]
        initial = root_inventory(roots)
        prefix = ['sudo', '-n', '-u', name, 'env', '-i', 'PATH=/usr/bin:/bin',
                  'LANG=C.UTF-8', f'HOME={home}', f'LD_LIBRARY_PATH={out}',
                  f'TMPDIR={app_storage / "tmp"}']
        command = [str(binary), str(profile), str(app_storage / 'cef'), '--ozone-platform=headless',
                   '--use-gl=angle', '--use-angle=swiftshader', '--disable-background-networking']
        with Client(out, evidence / 'app', launch_prefix=prefix, launch_environment=os.environ,
                    command=command, abort_callback=lambda process: abort_account(name, process)) as client:
            result, guest_baseline = exercise(client, base, roots, profile)
        final = root_inventory(roots)
        inventory_equal(guest_baseline, final)
        assert_no_runtime_entries(out)
        result.update(final_inventory_paths=len(final), final_encrypted_backing=encrypted_inventory(profile),
                      app_startup_changes={path: dict(before=initial.get(path), after=guest_baseline.get(path))
                                           for path in sorted(initial.keys() | guest_baseline.keys())
                                           if initial.get(path) != guest_baseline.get(path)})
    (evidence / 'results.json').write_text(json.dumps(result, indent=2) + '\n')
    print('GUEST_COMBINED_PASS', flush=True)


if __name__ == '__main__':
    main()
