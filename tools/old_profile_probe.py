#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""An update keeps what users have: a page fills every kind of storage in a profile of an
older release, encrypted and not, and the new build finds all that such a profile keeps, twice."""
import argparse
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import shutil
import tempfile
import threading

from guest_test_support.sdk_compile import compile_consumer, compile_with_sdk
from regular_download_probe import App
from workspace import temp_path, validate_output, workspace_path

REPO = Path(__file__).resolve().parents[1]
WORK = workspace_path(REPO)
SOURCE = REPO / 'tools/guest_test_support/regular_download_probe.cc'
MODES = ('disk', 'encrypted')
SITE = 'oldprofile.localhost'
AGGRESSIVE = 0
WORKER = """addEventListener('install', event => event.waitUntil(skipWaiting()));
addEventListener('activate', event => event.waitUntil(clients.claim()));
addEventListener('fetch', event => { if (event.request.url.endsWith('/from-worker'))
    event.respondWith(new Response('worker words')); });"""
# Every kind of storage once small and, where it matters, once too large for its own file.
SCRIPT = """
const large = 'large words '.repeat(100000);
const done = request => new Promise((yes, no) => { request.onsuccess = () => yes(request.result);
                                                  request.onerror = () => no(request.error); });
const database = () => { const open = indexedDB.open('words', 3);
    open.onupgradeneeded = () => open.result.createObjectStore('store', {keyPath: 'id'}).createIndex('kind', 'kind');
    return done(open); };
async function fill() {
    document.cookie = 'old=cookie words; max-age=8640000';
    localStorage.setItem('small', 'local words'); localStorage.setItem('large', large);
    const db = await database(), change = db.transaction('store', 'readwrite');
    for (let id = 0; id < 300; id++) change.objectStore('store').put({id, kind: 'k' + id % 3, date: new Date(id), text: 'row ' + id});
    change.objectStore('store').put({id: 1000, kind: 'file', file: new Blob([large], {type: 'text/plain'})});
    await new Promise((yes, no) => { change.oncomplete = yes; change.onabort = no; });
    const cache = await caches.open('words'); await cache.put('/cached', new Response('cached words'));
    const folder = await navigator.storage.getDirectory();
    const file = await (await folder.getFileHandle('words.txt', {create: true})).createWritable();
    await file.write(large); await file.close();
    await navigator.serviceWorker.register('/worker.js'); await navigator.serviceWorker.ready;
    return true;
}
async function read() {
    const db = await database(), store = db.transaction('store').objectStore('store');
    const file = (await done(store.get(1000)))?.file, row = await done(store.get(299));
    const folder = await navigator.storage.getDirectory();
    const saved = await folder.getFileHandle('words.txt').then(handle => handle.getFile(), () => null);
    return {
        cookie: document.cookie, local: localStorage.getItem('small'), localLarge: localStorage.getItem('large') === large,
        rows: await done(db.transaction('store').objectStore('store').index('kind').count('k1')),
        row: row && [row.text, row.date.getTime()], blob: !!file && await file.text() === large,
        cached: await caches.match('/cached').then(answer => answer ? answer.text() : null),
        file: !!saved && await saved.text() === large,
        worker: await fetch('/from-worker').then(answer => answer.text()),
    };
}"""
FILLED = dict(cookie='old=cookie words', local='local words', localLarge=True, rows=100, row=['row 299', 299],
              blob=True, cached='cached words', file=True, worker='worker words')
# An encrypted profile holds these in memory only (docs/encrypted-profiles.md).
IN_MEMORY = {'encrypted': {'cached', 'file', 'worker'}, 'disk': set()}


def lost(found, mode):
    """What a profile no longer has although it keeps it, by name."""
    return {name: found.get(name) for name, value in FILLED.items()
            if name not in IN_MEMORY[mode] and found.get(name) != value}


@contextmanager
def site():
    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            script = self.path == '/worker.js'
            body = (WORKER if script else '<!doctype html><title>old</title><script>' + SCRIPT + '</script>'
                    if self.path == '/' else 'server words').encode()
            self.send_response(200)
            self.send_header('Content-Type', 'text/javascript' if script else 'text/html')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *_args):
            pass
    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    server.daemon_threads = True
    server.handle_error = lambda *_args: None
    thread = threading.Thread(target=server.serve_forever)
    thread.start()
    try:
        yield f'http://{SITE}:{server.server_port}/'
    finally:
        server.shutdown()
        thread.join()
        server.server_close()


def session(build, root, mode, url, code, evidence):
    """One run of the app. Returns what the page answered and what the profile says about itself."""
    binary, library = build
    disk = {'PROBE_PROFILE_ON_DISK': str(root / 'app/regular')} if mode == 'disk' else {}
    app = App(binary, library, root, extra=disk)
    try:
        app.ask('context', 'context', 'context', mode='encrypted' if mode == 'encrypted' else 'default',
                path=str(root / 'profile'))
        about = {}
        if code == 'fill()':
            app.ask('adblock-mode', 'context', 'adblock-mode', mode=AGGRESSIVE)
        after = len(app.events)
        app.send('protection', 'context', url=url)
        about['adblock'] = app.wait('protection', 'context', after=after)['adblock']
        if mode == 'encrypted' and code != 'fill()':
            about['sites'] = app.ask('records', 'context', 'records')['domains']
        (root / 'folder').mkdir(exist_ok=True)
        app.send('view', 'view', context='context', url=url, folder=str(root / 'folder'))
        app.wait('loaded', 'view', lambda row: row['url'] == url and row['status'] == 200)
        after = len(app.events)
        app.send('script', 'view', code=code + ".then(value => console.log('answer ' + JSON.stringify(value)), "
                                               "error => console.log('refused ' + error))")
        text = app.wait('console', 'view', lambda row: row['text'].startswith(('answer ', 'refused ')), after)['text']
        assert text.startswith('answer '), text
        app.quit()
        return json.loads(text[len('answer '):]), about
    finally:
        app.close()
        shutil.copy(root / 'stderr.log', evidence / f'stderr-{mode}.log')


def run_mode(old, new, mode, evidence):
    root = Path(tempfile.mkdtemp(prefix='op-', dir=temp_path(WORK)))
    try:
        with site() as url:
            session(old, root, mode, url, 'fill()', evidence)
            found, before = session(old, root, mode, url, 'read()', evidence)
            assert not lost(found, mode), ('the old release does not keep it itself', lost(found, mode))
            assert mode != 'encrypted' or before['sites'] == [SITE], before
            for time_ in ('first', 'second'):
                found, about = session(new, root, mode, url, 'read()', evidence)
                assert not lost(found, mode), (time_, lost(found, mode))
                assert about == before, (time_, about, before)
        return dict(mode=mode, pass_=True, about=about)
    except Exception as error:
        return dict(mode=mode, pass_=False, error=f'{type(error).__name__}: {error}'[:900])
    finally:
        shutil.rmtree(root, ignore_errors=True)


def with_sdk(sdk, name, evidence):
    folder, library = evidence / name, sdk.resolve() / 'lib'
    folder.mkdir()
    compile_with_sdk(SOURCE, library / 'alloy_old_profile_probe', sdk.resolve(), folder)
    return library / 'alloy_old_profile_probe', library


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--old', type=Path, required=True, help='the unpacked SDK of the older release')
    where = parser.add_mutually_exclusive_group(required=True)
    where.add_argument('--out', type=Path, help='a build in this workspace')
    where.add_argument('--sdk', type=Path, help='the unpacked SDK of the new release')
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--mode', action='append', choices=MODES)
    args = parser.parse_args()
    evidence = args.evidence.resolve()
    assert evidence.is_relative_to(WORK) and Path(os.environ['TMPDIR']).resolve() == temp_path(WORK)
    evidence.mkdir(parents=True)
    old = with_sdk(args.old, 'old', evidence)
    if args.sdk:
        new = with_sdk(args.sdk, 'new', evidence)
    else:
        library = args.out.resolve()
        validate_output(WORK, library, REPO)
        (evidence / 'new').mkdir()
        compile_consumer(SOURCE, library / 'alloy_old_profile_probe', library, evidence / 'new')
        new = library / 'alloy_old_profile_probe', library
    rows = [run_mode(old, new, mode, evidence) for mode in args.mode or MODES]
    (evidence / 'results.json').write_text(json.dumps(rows, indent=1) + '\n')
    for row in rows:
        print('PASS' if row['pass_'] else 'FAIL', row['mode'], row.get('about') or row.get('error'), flush=True)
    if not all(row['pass_'] for row in rows):
        return 1
    print('OLD_PROFILES_PASS', flush=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
