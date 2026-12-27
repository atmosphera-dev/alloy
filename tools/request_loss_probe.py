#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Requests of regular views whose network process ends under them.

The page and the app must each hear once how such a request ended, and the view
must go on with the new network process. Every case runs in its own app process,
once as a page load and once as a fetch. The same steps without a kill succeed."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager, suppress
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import shutil
import signal
import tempfile
import threading
import time
import traceback

from guest_test_support.sdk_compile import compile_consumer
from regular_download_probe import App, crash_stack
from workspace import temp_path, validate_output, workspace_path

REPO = Path(__file__).resolve().parents[1]
WORK = workspace_path(REPO)
SUPPORT = REPO / 'tools/guest_test_support'
MODES = ('default', 'stateless', 'memory', 'encrypted')
COOKIE_MODES = ('memory', 'encrypted')  # The others store no cookies.
SITE = 'requestsite.localhost'
WAIT = 60  # Only ends a stuck case; no result depends on how long something takes.
OWN = '<!doctype html><title>own</title>from the app'
BODY = ("<!doctype html><title>probe</title><script>console.log('read')</script>" + 'x' * 200000).encode()
UR_SUCCESS = 1
ERR_FAILED = -2

# What the app does with the request, when the network process ends, and who answers. A stopped
# process takes questions without an answer before its end.
CASES = {
    'waiting': dict(path='slow', at='asked'),
    'half-received': dict(path='half', at='read'),
    'held': dict(path='held', at='held'),
    'held-new-network': dict(path='held', at='held', renewed=True),
    'cookies': dict(path='cookies', at='cookie-filter', stopped=True),
    'filtered': dict(path='filtered/half', at='read'),
    'own-answer': dict(path='held/own', at='held', succeeds=True),
    'own-answer-saves-cookies': dict(path='held/own/cookies', at='held', succeeds=True,
                                     modes=COOKIE_MODES),
}


def selection(names, modes):
    """Every case with and without a kill, in each mode that knows it."""
    return [(mode, name, kind, kill) for name in names for kind in ('page', 'fetch')
            for kill in (False, True) for mode in modes if mode in CASES[name].get('modes', MODES)]


def before_next_load(rows):
    """The events up to the load after this one. A second after an error Chromium loads the page again by itself."""
    ended = False
    for index, row in enumerate(rows):
        if row['event'] == 'loading':
            if ended and row['loading']:
                return rows[:index]
            ended = ended or not row['loading']
    return rows


def check_outcome(name, kind, kill, rows, url):
    """The page and the app heard once how the first request for this address ended."""
    case = CASES[name]
    first = next(row['request'] for row in rows if row['event'] == 'requested' and row['url'] == url)
    complete = [row['status'] for row in rows if row['event'] == 'request-complete' and row['request'] == first]
    if kind == 'page':
        rows = before_next_load(rows)
    errors = [row['error'] for row in rows if row['event'] == 'load-error' and row['url'] == url]
    texts = [row['text'] for row in rows
             if row['event'] == 'console' and row['text'].startswith(('fetched ', 'failed '))]
    seen = dict(complete=complete, errors=errors, texts=texts)
    good = not kill or case.get('succeeds', False)
    assert len(complete) == 1 and (complete[0] == UR_SUCCESS) == good, seen
    if kind == 'page':
        assert errors == ([] if good else [ERR_FAILED]) and not texts, seen
    elif good:
        assert texts == [f"fetched {len(OWN if 'own' in case['path'] else BODY)}"], seen
    else:
        assert len(texts) == 1 and texts[0].startswith('failed '), seen
    return seen


@contextmanager
def site_server():
    """Answers at once, except for `slow` (nothing) and `half` (half the body) until `go` is set."""
    go, asked = threading.Event(), threading.Event()

    class Handler(BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def do_GET(self):
            if 'slow' in self.path:
                asked.set()
                go.wait()
            try:
                self.send_response(200)
                self.send_header('Content-Type', 'text/html')
                self.send_header('Cache-Control', 'no-store')
                self.send_header('Content-Length', str(len(BODY)))
                self.end_headers()
                self.wfile.write(BODY[:len(BODY) // 2])
                self.wfile.flush()
                if 'half' in self.path:
                    go.wait()
                self.wfile.write(BODY[len(BODY) // 2:])
            except OSError:
                self.close_connection = True

        def log_message(self, *_args):
            pass

    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    server.daemon_threads = True
    server.handle_error = lambda *_args: None  # A killed network process resets its connections.
    thread = threading.Thread(target=server.serve_forever)
    thread.start()
    try:
        yield server.server_port, go, asked
    finally:
        go.set()
        server.shutdown()
        thread.join()
        server.server_close()


def network_process(app):
    """The network service among the descendants of the app, or None."""
    parents = {}
    for entry in Path('/proc').iterdir():
        if entry.name.isdigit():
            try:
                fields = (entry / 'stat').read_text().rpartition(')')[2].split()
                command = (entry / 'cmdline').read_bytes()
            except OSError:
                continue
            if fields[0] != 'Z':
                parents[int(entry.name)] = int(fields[1]), command
    for pid, (parent, command) in parents.items():
        if b'--utility-sub-type=network.mojom.NetworkService' in command:
            while parent in parents and parent != app.process.pid:
                parent = parents[parent][0]
            if parent == app.process.pid:
                return pid
    return None


class NetworkProcess:
    """The current network process of the app, held by a descriptor, so no signal can reach another one."""
    def __init__(self, app):
        self.pid = until(lambda: network_process(app), 'no network process')
        self.descriptor = os.pidfd_open(self.pid)
        if network_process(app) != self.pid:
            os.close(self.descriptor)
            raise AssertionError('the network process changed')

    def __enter__(self):
        return self

    def send(self, number):
        signal.pidfd_send_signal(self.descriptor, number)

    def __exit__(self, *_error):
        """A failed case leaves no stopped process behind."""
        with suppress(ProcessLookupError):
            self.send(signal.SIGKILL)
        os.close(self.descriptor)


def until(check, why):
    deadline = time.monotonic() + WAIT
    while not (found := check()):
        assert time.monotonic() < deadline, why
        time.sleep(0.02)
    return found


def loaded(app, url, after=0):
    """The page has loaded and no event of its load is still to come."""
    row = app.wait('loaded', 'view', lambda row: row['url'] == url, after)
    assert row['status'] == 200, row
    app.wait('loading', 'view', lambda row: not row['loading'], app.events.index(row))


def request(app, url, kind):
    """Starts the request and returns the position in the events before it."""
    after = len(app.events)
    if kind == 'page':
        app.send('load', 'view', url=url)
    else:
        app.send('script', 'view', code=f"""(async () => {{ try {{
            const reader = (await fetch('{url}')).body.getReader();
            let length = 0;
            for (let part; !(part = await reader.read()).done; length += part.value.length)
              if (!length) console.log('read');
            console.log('fetched ' + length);
          }} catch (error) {{ console.log('failed ' + error.name); }} }})()""")
    return after


def outcome(app, url, kind, after):
    """How the request ended: for the page, then for the app."""
    if kind == 'page':
        app.wait('loading', 'view', lambda row: not row['loading'], after)
    else:
        app.wait('console', 'view', lambda row: row['text'].startswith(('fetched ', 'failed ')), after)
    app.wait('request-complete', 'view', lambda row: row['url'] == url, after)


def run(app, server, mode, name, kind, kill, root):
    port, go, asked = server
    case = CASES[name]
    app.ask('context', 'context', 'context', mode=mode, path=str(root / 'profile'))
    plain, url = (f'http://{SITE}:{port}/{path}' for path in ('plain', case['path']))
    app.send('view', 'view', context='context', url=plain, folder=str(root), requests=True)
    loaded(app, plain)
    with NetworkProcess(app) as network:
        if kill and case.get('stopped'):
            network.send(signal.SIGSTOP)
        after = request(app, url, kind)
        if case['at'] == 'asked':
            assert asked.wait(WAIT), 'the server was not asked'
        elif case['at'] == 'read':
            app.wait('console', 'view', lambda row: row['text'] == 'read', after)
            if 'filtered' in case['path']:
                app.wait('response-filter', 'view', after=after)
        else:
            app.wait(case['at'], 'view', after=after)
        if case['path'] == 'held/own/cookies':
            if kill:
                network.send(signal.SIGSTOP)
            app.ask('continue', 'view', 'continued')
            app.wait('cookie-save', 'view', after=after)
        app.ask('settle', 'view', 'settled')
        if kill:
            network.send(signal.SIGKILL)
            until(lambda: network_process(app) != network.pid, 'the network process stayed')
            if case.get('renewed'):
                until(lambda: network_process(app), 'no new network process')
        if case['path'] in ('held', 'held/own'):
            app.ask('continue', 'view', 'continued')
        if not kill:
            go.set()
        outcome(app, url, kind, after)
        app.answers('view')
        loaded(app, plain + '?again', request(app, plain + '?again', 'page'))  # Whatever comes twice has come by then.
        app.answers('view')
        assert kill or network_process(app) == network.pid, 'the network process changed without a kill'
        app.quit()
    return check_outcome(name, kind, kill, app.events[after:], url)


def run_case(context, mode, name, kind, kill):
    label = f'{name}-{kind}-{mode}' + ('' if kill else '-kept')
    evidence = context['evidence'] / label
    evidence.mkdir(parents=True)
    # Chromium's sockets need short paths, so the case works outside the evidence.
    root = Path(tempfile.mkdtemp(prefix='rl-', dir=temp_path(WORK)))
    row, app = dict(case=label), None
    try:
        with site_server() as server:
            app = App(context['binary'], context['library'], root)
            row.update(pass_=True, detail=run(app, server, mode, name, kind, kill, root))
    except Exception as error:
        text = (root / 'stderr.log').read_text(errors='replace')
        row.update(pass_=False, error=f'{type(error).__name__}: {error}'[:600], stack=crash_stack(text),
                   trace=traceback.format_exc()[-1200:])
    finally:
        if app:
            app.close()
            (evidence / 'events.json').write_text(
                '\n'.join(json.dumps(event) for event in app.events) + '\n')
        shutil.copy(root / 'stderr.log', evidence / 'stderr.log')
        shutil.rmtree(root, ignore_errors=True)
    (evidence / 'result.json').write_text(json.dumps(row, indent=1) + '\n')
    print(('PASS' if row['pass_'] else 'FAIL'), label,
          row['detail'] if row['pass_'] else ' | '.join([row['error'][:300], *row['stack'][:4]]), flush=True)
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--case', action='append', choices=CASES)
    parser.add_argument('--mode', action='append', choices=MODES)
    parser.add_argument('--jobs', type=int, default=4)
    args = parser.parse_args()
    chosen = selection(args.case or CASES, args.mode or MODES)
    if not chosen:
        parser.error('none of these cases runs in these modes')
    out, evidence = args.out.resolve(), args.evidence.resolve()
    validate_output(WORK, out, REPO)
    assert evidence.is_relative_to(WORK) and Path(os.environ['TMPDIR']).resolve() == temp_path(WORK)
    evidence.mkdir(parents=True)
    binary = out / 'alloy_request_loss_probe'
    compile_consumer(SUPPORT / 'regular_download_probe.cc', binary, out, evidence)
    context = dict(binary=binary, library=out, evidence=evidence)
    with ThreadPoolExecutor(args.jobs) as pool:
        rows = list(pool.map(lambda each: run_case(context, *each), chosen))
    (evidence / 'results.json').write_text(json.dumps(rows, indent=1) + '\n')
    failed = [row for row in rows if not row['pass_']]
    print(f'{len(rows) - len(failed)} passed, {len(failed)} failed', flush=True)
    if failed:
        return 1
    print('REQUEST_LOSS_PASS', flush=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
