#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Downloads, notifications, background sync, page source, media links and idling in
regular off-screen views.

Every case runs in its own app process, once per storage mode. The app decides
through CefDownloadHandler; the case checks what the page, the app, the disk and
the session bus see afterwards."""
import argparse
import base64
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager, suppress
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import itertools
import json
import os
from pathlib import Path
import queue
import select
import shutil
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time
import traceback
from urllib.parse import parse_qs, urlsplit
import zlib

from guest_test_support.fixtures import Fixtures
from guest_test_support.sdk_compile import compile_consumer, compile_with_sdk
from workspace import temp_path, validate_output, workspace_path

REPO = Path(__file__).resolve().parents[1]
WORK = workspace_path(REPO)
SUPPORT = REPO / 'tools/guest_test_support'
MODES = ('default', 'stateless', 'memory', 'encrypted')
SITE = 'downloadsite.localhost'
OTHER = 'othersite.localhost'
SECRET_PATH = 'privateaddress'
SECRET_NAME = 'privatefilename'
SECRET_FOLDER = 'privatefolder'
WAIT = 60  # Only ends a stuck case; no result depends on how long something takes.

BODY = bytes(range(251)) * 4000


def png(size):
    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))
    rows = b''.join(b'\0' + b'\x20\x60\xa0' * size for _ in range(size))
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', size, size, 8, 2, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b''))


PNG = png(64)
LARGE = bytes(range(251)) * 133700  # Over 33 MB, more than the browser and all sockets hold.
SMALL = bytes((index * 7) % 256 for index in range(5000))
BYTES = 'Uint8Array.from({length:5000},(_,i)=>(i*7)%256)'
LINK = "const a=document.createElement('a');a.id='go';a.textContent='go';document.body.append(a);"
BUTTON = "const b=document.createElement('button');b.id='go';document.body.append(b);b.onclick=()=>{%s};"
BLOB = f"URL.createObjectURL(new Blob([{BYTES}],{{type:'application/octet-stream'}}))"
KINDS = {
    'link': (f"{LINK}a.href='/{SECRET_PATH}/bytes';a.download='{SECRET_NAME}.bin'", BODY),
    'attachment': (f"{LINK}a.href='/{SECRET_PATH}/attachment'", BODY),
    'unshown': (f"{LINK}a.href='/{SECRET_PATH}/{SECRET_NAME}.zip'", BODY),
    'blob': (f"{LINK}a.href={BLOB};a.download='{SECRET_NAME}.bin'", SMALL),
    'data': (f"{LINK}a.href='data:application/octet-stream;base64,'+btoa(String.fromCharCode(...{BYTES}));"
             f"a.download='{SECRET_NAME}.bin'", SMALL),
    'script': (BUTTON % f"const l=document.createElement('a');l.href={BLOB};l.download='{SECRET_NAME}.bin';l.click()",
               SMALL),
    'popup': (BUTTON % f"window.open('/{SECRET_PATH}/attachment','w','width=320,height=240')", BODY),
}
SEVERAL = 9
ASK = f"""
const ask = {{
  notifications: () => Notification.requestPermission(),
  location: () => new Promise(done => navigator.geolocation.getCurrentPosition(
    () => done('granted'), error => done(error.code === 1 ? 'denied' : 'error ' + error.code))),
  clipboard: () => navigator.clipboard.readText().then(() => 'granted'),
  windows: () => getScreenDetails().then(() => 'granted'),
}};
let next = 'none';
const answer = what => ask[what]().catch(error => error.name).then(text => console.log(`answer ${{what}} ${{text}}`));
{BUTTON % 'answer(next)'}"""
SCRIPTS = {
    'none': '',
    'clears': """const has=()=>{try{return document.cookie+localStorage.length}catch{return 0}};
        document.cookie='a=1';try{localStorage.a=1}catch{}const before=has();
        fetch('/clear').then(()=>parent.postMessage(before+'-'+has(),'*'));""",
    **{f'clearing{kind}': f"""onmessage=event=>console.log('cleared '+event.data);
        const f=document.createElement('iframe');f.credentialless={str(bool(kind)).lower()};
        f.src=`http://{OTHER}:${{location.port}}/page?kind=clears`;document.body.append(f)"""
       for kind in ('', '-nonce')},
    'ask': ASK,
    'several': BUTTON % (f"for(let i=0;i<{SEVERAL};++i){{const a=document.createElement('a');"
                         f"a.href='/{SECRET_PATH}/bytes?'+i;a.download='{SECRET_NAME}-'+i+'.bin';a.click()}}"),
    'dropped': f"{LINK}a.href='/{SECRET_PATH}/dropped';a.download='{SECRET_NAME}.bin'",
    'dropped-attachment': f"{LINK}a.href='/{SECRET_PATH}/attachment/dropped'",
    'large': f"{LINK}a.href='/{SECRET_PATH}/large';a.download='{SECRET_NAME}.bin'",
    'large-attachment': f"{LINK}a.href='/{SECRET_PATH}/attachment/large'",
    'held': f"{LINK}a.href='/{SECRET_PATH}/held';a.download='{SECRET_NAME}.bin'",
    'held-attachment': f"{LINK}a.href='/{SECRET_PATH}/attachment/held'",
    'held-popup': BUTTON % f"window.open('/{SECRET_PATH}/attachment/held','w','width=320,height=240')",
    'clipboard': """const e=document.createElement('div');e.id='go';e.contentEditable=true;e.innerHTML='own <b>words</b>';
        document.body.append(e);e.onclick=()=>getSelection().selectAllChildren(e);
        e.onpaste=async event=>{event.preventDefault();const d=event.clipboardData,file=d.files[0];
          const row={text:d.getData('text/plain'),html:d.getData('text/html')};
          row.picture=file?[file.type,(await createImageBitmap(file)).width]:null;console.log('pasted '+JSON.stringify(row))};
        window.picture=async()=>{const c=new OffscreenCanvas(9,9);c.getContext('2d').fillRect(0,0,9,9);
          await navigator.clipboard.write([new ClipboardItem({'image/png':await c.convertToBlob()})])};""",
    'folder': """const i=document.createElement('input');i.id='go';i.type='file';i.webkitdirectory=true;
        document.body.append(i);i.onchange=async()=>console.log('chosen '+JSON.stringify(Object.fromEntries(
          await Promise.all([...i.files].map(async each=>[each.webkitRelativePath,await each.text()])))));""",
    **{name: script for name, (script, _) in KINDS.items()},
}
PAGE = """<!doctype html><meta charset=utf-8><title>probe</title>
<style>#go{position:absolute;left:0;top:0;width:200px;height:80px;display:block}</style><body>
<script>addEventListener('mousemove', () => console.log('pointed'), {once: true});%s</script>"""
WORKER = """
oninstall = () => skipWaiting();
onactivate = event => event.waitUntil(clients.claim());
const tell = async text => (await clients.matchAll()).forEach(client => client.postMessage(text));
onsync = event => event.waitUntil(tell('sync ' + event.tag));
onnotificationclick = event => event.waitUntil((async () => {
  await tell(event.action ? 'button ' + event.action : 'click ' + event.notification.tag);
  if (event.notification.tag === 'opens') {
    await clients.openWindow('/page?kind=none').catch(() => null);
    await tell('opened');
  }
})());
onnotificationclose = event => event.waitUntil(tell('close ' + event.notification.tag));
"""
WITH_WORKER = """(async () => { try {
  navigator.serviceWorker.onmessage = event => console.log('worker ' + event.data);
  await navigator.serviceWorker.register('/worker.js');
  const registration = await navigator.serviceWorker.ready;
  if (!navigator.serviceWorker.controller)
    await new Promise(done => navigator.serviceWorker.oncontrollerchange = done);
  %s
} catch (error) { console.log('refused ' + error.name + ' ' + error.message); } })()"""


class Held:
    """A response that stops halfway until the case lets it finish."""
    def __init__(self):
        self.release = threading.Event()
        self.lost = threading.Event()
        self.given_up = threading.Event()  # The browser closed the connection.
        self.complete = threading.Event()  # A small file was sent.
        self.sent = 0  # Of the last large response, by what the connection took.
        self.ranges = []  # Asked for by requests that go on with a dropped response.


@contextmanager
def site_server():
    held = Held()

    class Handler(BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def reply(self, body, kind, **headers):
            self.send_response(200)
            self.send_header('Content-Type', kind)
            self.send_header('Content-Length', str(len(body)))
            for name, value in headers.items():
                self.send_header(name.replace('_', '-'), value)
            self.end_headers()
            self.wfile.write(body)

        def start(self, body, path, offset=0, **headers):
            """The headers of a file, or of its rest."""
            self.send_response(206 if offset else 200)
            self.send_header('Content-Type', 'application/octet-stream')
            self.send_header('Content-Length', str(len(body) - offset))
            if offset:
                self.send_header('Content-Range', f'bytes {offset}-{len(body) - 1}/{len(body)}')
            if '/attachment/' in path:
                self.send_header('Content-Disposition', f'attachment; filename="{SECRET_NAME}.bin"')
            for name, value in headers.items():
                self.send_header(name.replace('_', '-'), value)
            self.end_headers()

        def do_GET(self):
            url = urlsplit(self.path)
            if url.path == '/page':
                script = SCRIPTS[parse_qs(url.query).get('kind', ['none'])[0]]
                self.reply((PAGE % script).encode(), 'text/html')
            elif url.path == '/clear':
                self.reply(b'', 'text/plain', Clear_Site_Data='"cookies", "storage"')
            elif url.path == '/worker.js':
                self.reply(WORKER.encode(), 'text/javascript')
            elif url.path in ('/icon.png', '/image.png'):
                self.reply(PNG, 'image/png')
            elif url.path.endswith('/bytes'):
                self.reply(BODY, 'application/octet-stream')
                held.complete.set()
            elif url.path.endswith('.zip'):
                self.reply(BODY, 'application/zip')
            elif url.path.endswith('/attachment'):
                self.reply(BODY, 'text/plain',
                           Content_Disposition=f'attachment; filename="{SECRET_NAME}.txt"')
                held.complete.set()
            elif url.path.endswith('/large'):
                self.start(LARGE, url.path)
                try:
                    for start in range(0, len(LARGE), 1 << 16):
                        self.wfile.write(LARGE[start:start + (1 << 16)])
                        held.sent = min(start + (1 << 16), len(LARGE))
                except OSError:
                    held.given_up.set()
                    self.close_connection = True
            elif url.path.endswith('/dropped'):
                offset = int((self.headers['Range'] or 'bytes=0-')[len('bytes='):].rstrip('-'))
                if offset:
                    held.ranges.append(offset)
                self.start(BODY, url.path, offset, ETag='"one"', Accept_Ranges='bytes')
                self.wfile.write(BODY[offset:len(BODY) if offset else len(BODY) // 2])
                self.wfile.flush()
                if not offset:
                    held.lost.wait()
                    self.close_connection = True
            elif url.path.endswith('/held'):
                self.start(BODY, url.path)
                try:
                    self.wfile.write(BODY[:len(BODY) // 2])
                    self.wfile.flush()
                    closed = select.poll()
                    closed.register(self.connection, select.POLLRDHUP)
                    while not held.release.wait(0.05):
                        if closed.poll(0):
                            held.given_up.set()
                            return
                        if held.lost.is_set():
                            return
                    self.wfile.write(BODY[len(BODY) // 2:])
                except OSError:
                    held.given_up.set()
                finally:
                    self.close_connection = True
            else:
                self.send_error(404)

        def log_message(self, *_args):
            pass

    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    server.daemon_threads = True
    thread = threading.Thread(target=server.serve_forever)
    thread.start()
    try:
        yield server.server_port, held
    finally:
        held.release.set()
        held.lost.set()
        server.shutdown()
        thread.join()
        server.server_close()


class Stopped(Exception):
    """The app process ended although the case still needed it."""


class Missing(AssertionError):
    """The app is running but never reported the event a case waits for."""


def display_access(environment):
    """What a program needs to reach the X11 display. Not every display asks for an authority."""
    return {name: environment[name] for name in ('DISPLAY', 'XAUTHORITY') if name in environment}


class App:
    platform = 'headless'

    def __init__(self, binary, library, root, bus=None, data=None, switches=(), extra=None):
        self.root = root
        folders = {name: root / name for name in ('home', 'config', 'data', 'cache', 'tmp', 'run')}
        # Without its own Downloads folder a home hides what the browser puts there.
        for folder in (*folders.values(), folders['home'] / 'Downloads'):
            folder.mkdir(mode=0o700, exist_ok=True)
        environment = {
            'PATH': f'{root}/bin:/usr/bin:/bin', 'LANG': 'C.UTF-8', 'LD_LIBRARY_PATH': str(library),
            'HOME': str(folders['home']), 'XDG_CONFIG_HOME': str(folders['config']),
            'XDG_DATA_HOME': str(folders['data']), 'XDG_CACHE_HOME': str(folders['cache']),
            'XDG_RUNTIME_DIR': str(folders['run']), 'TMPDIR': str(folders['tmp']),
            'DBUS_SESSION_BUS_ADDRESS': bus or 'disabled:', **(extra or {}),
        }
        if self.platform == 'x11':
            environment.update(display_access(os.environ))
        self.errors = (root / 'stderr.log').open('ab')
        self.process = subprocess.Popen(
            [binary, data or root / 'app', f'--ozone-platform={self.platform}', '--disable-gpu',
             '--disable-gpu-compositing', *switches], cwd=library, env=environment, stdin=subprocess.PIPE,
            stdout=subprocess.PIPE, stderr=self.errors, text=True, bufsize=1)
        self.events = []
        self.arrivals = queue.Queue()
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()
        try:
            self.wait('ready', 'app')
        except BaseException:
            self.close()  # The caller never gets this object, so nobody else could.
            raise

    def read(self):
        for line in self.process.stdout:
            if line.startswith('{'):
                self.arrivals.put(json.loads(line))
        self.arrivals.put(None)

    def send(self, verb, name='', **fields):
        try:
            self.process.stdin.write(json.dumps(dict(fields, do=verb, name=name)) + '\n')
        except BrokenPipeError:
            raise Stopped(f'before {verb}') from None

    def wait(self, event, name, matches=lambda row: True, after=0, limit=WAIT):
        """The first matching event since `after`, whether or not it has arrived yet."""
        position = after
        deadline = time.monotonic() + limit
        while True:
            while position < len(self.events):
                row = self.events[position]
                position += 1
                if row['event'] == event and row['name'] == name and matches(row):
                    return row
            try:
                left = deadline - time.monotonic()
                if left <= 0:  # A busy page always has another event to offer.
                    raise queue.Empty
                row = self.arrivals.get(timeout=left)
            except queue.Empty:
                raise Missing(f'No {event} for {name}; last events: {self.events[-6:]}') from None
            if row is None:
                raise Stopped(f'waiting for {event}, exit code {self.process.wait(WAIT)}')
            self.events.append(row)

    def ask(self, verb, name, event, check=True, **fields):
        after = len(self.events)
        self.send(verb, name, **fields)
        row = self.wait(event, name, after=after)
        assert not check or row.get('ok', True), row
        return row

    def seen(self, event, name):
        return [row for row in self.events if row['event'] == event and row['name'] == name]

    def answers(self, view):
        """The page still runs script, so its view, renderer and browser process are alive."""
        after = len(self.events)
        self.send('script', view, code="console.log('alive ' + 6 * 7)")
        self.wait('console', view, lambda row: row['text'] == 'alive 42', after)

    def accepts_input(self, view):
        """A view drops input until its page has been shown, so point until the page notices."""
        deadline = time.monotonic() + WAIT
        while True:
            self.send('point', view)
            try:
                return self.wait('console', view, lambda row: row['text'] == 'pointed', limit=0.5)
            except Missing:
                assert time.monotonic() < deadline, f'{view} takes no input'

    def state(self, view, state, after=0):
        return self.wait('update', view, lambda row: row['state'] == state, after)

    def quit(self):
        self.send('quit')
        self.ends()

    def ends(self):
        self.process.stdin.close()  # The app reads commands until its input ends.
        self.wait('shutdown', 'app')
        code = self.process.wait(WAIT)
        assert code == 0, f'exit code {code}'

    def close(self):
        if self.process.poll() is None:
            self.process.kill()
        self.process.wait()
        self.reader.join()  # It ends with the last process that can write.
        self.process.stdout.close()
        self.errors.close()


class Case:
    def __init__(self, context, mode, name):
        self.binary, self.library = context['binary'], context['library']
        self.evidence = context['evidence'] / f'{name}-{mode}'
        self.evidence.mkdir(parents=True)
        self.mode, self.name = mode, name
        # Chromium's sockets need short paths, so the case works outside the evidence.
        self.root = Path(tempfile.mkdtemp(prefix='rd-', dir=temp_path(WORK)))
        self.folder = self.root / SECRET_FOLDER
        self.folder.mkdir()

    def page(self, kind='none', site=SITE):
        return f'http://{site}:{self.port}/page?kind={kind}'

    def context(self, app, name='context', mode=None, profile='profile'):
        return app.ask('context', name, 'context', mode=mode or self.mode,
                       path=str(self.root / profile))

    def view(self, app, kind='none', name='view', context='context', folder=None, site=SITE):
        folder = folder or self.folder
        folder.mkdir(exist_ok=True)
        app.send('view', name, context=context, url=self.page(kind, site), folder=str(folder))
        row = app.wait('loaded', name)
        assert row['status'] == 200, row
        app.accepts_input(name)

    def files(self, folder=None):
        found = {}
        for path in (folder or self.folder).iterdir():
            with suppress(FileNotFoundError):  # The browser may be deleting it.
                found[path.name] = path.read_bytes()
        return found

    def eventually(self, check, why):
        """Waits for work the browser does on its own file threads."""
        deadline = time.monotonic() + WAIT
        while not check():
            sizes = {name: len(data) for name, data in self.files().items()}
            assert time.monotonic() < deadline, f'{why}; files: {sizes}'
            time.sleep(0.05)

    def downloaded(self, app, view='view', body=BODY, folder=None):
        app.wait('before-download', view)
        done = app.state(view, 'complete')
        files = self.files(folder)
        assert list(files.values()) == [body], {name: len(data) for name, data in files.items()}
        assert Path(done['path']).name in files, done
        return done


# Row 1: every kind of download arrives complete after the app was asked.
def kind_case(kind):
    def run(case, app):
        case.context(app)
        case.view(app, kind)
        app.send('click', 'view')
        view = 'view-popup' if kind == 'popup' else 'view'
        case.downloaded(app, view, KINDS[kind][1])
        app.answers('view')
        app.quit()
        return dict(asked=[row['event'] for row in app.events if row['event'] in
                           ('can-download', 'before-download')])
    return run


def slow_case(kind):
    """A page load that becomes a download outlives that load, however long the rest takes."""
    def run(case, app):
        case.context(app)
        case.view(app, kind)
        app.send('click', 'view')
        view = 'view-popup' if kind == 'held-popup' else 'view'
        app.wait('update', view, lambda row: row['received'] > 0 and row['path'])
        app.answers('view')
        case.held.release.set()
        case.downloaded(app, view)
        app.answers('view')
        app.quit()
    return run


def app_started(case, app):
    case.context(app)
    case.view(app)
    app.ask('app-download', 'view', 'app-download',
            url=f'http://{SITE}:{case.port}/{SECRET_PATH}/attachment')
    case.downloaded(app)
    app.answers('view')
    app.quit()


def after_devtools(case, app):
    """The DevTools download commands reach the same download manager."""
    case.context(app)
    case.view(app, 'link')
    for method in ('Page.setDownloadBehavior', 'Browser.setDownloadBehavior'):
        app.ask('devtools', 'view', 'devtools', method=method, params={'behavior': 'default'})
        app.answers('view')
    app.send('click', 'view')
    case.downloaded(app)
    app.quit()


# Row 2: the app refuses, stops, pauses or outlives a download.
def refused_first(case, app):
    case.context(app)
    case.view(app, 'link')
    app.ask('policy', 'view', 'policy', allowed=False, answer='save')
    app.send('click', 'view')
    app.wait('can-download', 'view')
    app.answers('view')
    app.quit()
    assert not app.seen('before-download', 'view') and not case.files(), case.files()


def refused_before(answer):
    def run(case, app):
        case.context(app)
        case.view(app, 'link')
        app.ask('policy', 'view', 'policy', allowed=True, answer=answer)
        app.send('click', 'view')
        app.wait('before-download', 'view')
        app.state('view', 'canceled')
        app.answers('view')
        app.quit()
        assert not case.files(), case.files()
    return run


def start_held(case, app, view='view', kind='held', **options):
    case.view(app, kind, view, **options)
    app.send('click', view)
    return app.wait('update', view, lambda row: row['received'] > 0 and row['path'])


def both_requests(run, kind='held'):
    """Once for a request of the page, once for a page load that became a download."""
    return {'': lambda case, app: run(case, app, kind),
            '-attachment': lambda case, app: run(case, app, kind + '-attachment')}


def given_up(case):
    """The download no longer holds its connection, so it holds no network either."""
    assert case.held.given_up.wait(WAIT), 'the connection of the ended download stayed open'


def cancelled(case, app, kind):
    case.context(app)
    item = start_held(case, app, kind=kind)
    app.send('cancel', 'view', id=item['id'])
    app.state('view', 'canceled')
    given_up(case)
    case.eventually(lambda: not case.files(), 'the partial file stayed')
    app.answers('view')
    app.quit()
    assert not case.files()


def paused(case, app, kind):
    case.context(app)
    item = start_held(case, app, kind=kind)
    app.send('pause', 'view', id=item['id'])
    app.wait('update', 'view', lambda row: row['paused'])
    case.held.release.set()
    app.answers('view')
    assert not [row for row in app.seen('update', 'view') if row['state'] == 'complete']
    app.send('resume', 'view', id=item['id'])
    case.downloaded(app)
    app.answers('view')
    app.quit()


def view_closed(case, app, kind):
    # CEF cancels the requests of a view that closes, and its download with them.
    case.context(app)
    case.view(app, name='other')
    start_held(case, app, kind=kind)
    app.ask('close', 'view', 'closed')
    given_up(case)
    case.eventually(lambda: not case.files(), 'the partial file stayed')
    case.held.release.set()
    app.answers('other')
    app.quit()
    assert not case.files(), case.files().keys()


def context_released(case, app, kind):
    case.context(app)
    case.context(app, 'other', mode='memory')
    case.view(app, name='other', context='other')
    start_held(case, app, kind=kind)
    app.ask('close', 'view', 'closed')
    if case.mode == 'encrypted':
        app.ask('lock', 'context', 'locked')
    app.ask('release', 'context', 'released')
    given_up(case)
    case.eventually(lambda: not case.files(), 'the partial file stayed')
    case.held.release.set()
    app.answers('other')
    app.quit()
    assert not case.files()


def app_ended(case, app, kind):
    case.context(app)
    start_held(case, app, kind=kind)
    app.quit()
    assert not case.files(), f'the partial file stayed: {list(case.files())}'


def server_lost(case, app, kind):
    """An interrupted download says so, and the view goes on with a working network."""
    case.context(app)
    start_held(case, app, kind=kind)
    case.held.lost.set()
    app.state('view', 'interrupted')
    after = len(app.events)
    app.send('load', 'view', url=case.page())
    assert app.wait('loaded', 'view', after=after)['status'] == 200
    app.answers('view')
    app.quit()


def resumed_by_itself(case, app, kind):
    """A download that goes on after a lost connection keeps the place that the app chose."""
    case.context(app)
    start_held(case, app, kind=kind)
    case.held.lost.set()
    case.downloaded(app)
    assert case.held.ranges, 'the server never heard from the download again'
    asked = app.seen('before-download', 'view')
    assert len(asked) == 1, asked
    app.answers('view')
    app.quit()
    return dict(ranges=case.held.ranges)


# While the question where a download goes is open.
def ask_later(case, app, kind, **options):
    """Clicks a download whose question stays open and returns the question."""
    case.view(app, kind, **options)
    app.ask('policy', 'view', 'policy', allowed=True, answer='later')
    app.send('click', 'view')
    return app.wait('before-download', 'view')


def answer(app, question, save):
    app.ask('answer', 'view', 'answered', id=question['id'], save=save)


def pause_while_asked(case, app):
    """The pause begins with the answer, and waiting for it costs nothing."""
    case.context(app)
    question = ask_later(case, app, 'held')
    app.wait('update', 'view')
    app.send('pause', 'view', id=question['id'])
    app.ask('settle', 'view', 'settled')
    used = processor_seconds(app.process.pid)
    time.sleep(10)
    used = processor_seconds(app.process.pid) - used
    assert used < 5, f'busy for {used} of 10 seconds with a wish to pause'
    answer(app, question, save=True)
    app.wait('update', 'view', lambda row: row['paused'] and row['path'])
    case.held.release.set()
    app.answers('view')
    assert not [row for row in app.seen('update', 'view') if row['state'] == 'complete']
    app.send('resume', 'view', id=question['id'])
    case.downloaded(app)
    app.quit()
    return dict(processor_seconds=used)


def pause_taken_back(case, app):
    case.context(app)
    question = ask_later(case, app, 'held')
    app.wait('update', 'view')
    app.send('pause', 'view', id=question['id'])
    app.send('resume', 'view', id=question['id'])
    app.ask('settle', 'view', 'settled')
    answer(app, question, save=True)
    case.held.release.set()
    case.downloaded(app)
    assert not [row for row in app.seen('update', 'view') if row['paused']]
    app.quit()


def pause_before_a_failed_place(case, app):
    """A wish to pause that the app has taken back does not stop the download at its next place."""
    case.context(app)
    question = ask_later(case, app, 'held')
    app.wait('update', 'view')
    app.send('pause', 'view', id=question['id'])
    app.ask('settle', 'view', 'settled')
    case.folder.chmod(0o500)
    try:
        answer(app, question, save=True)
        app.state('view', 'interrupted')
    finally:
        case.folder.chmod(0o700)
    case.held.release.set()
    app.ask('policy', 'view', 'policy', allowed=True, answer='save')
    after = len(app.events)
    app.send('resume', 'view', id=question['id'])
    app.wait('before-download', 'view', after=after)
    case.downloaded(app)
    assert not [row for row in app.seen('update', 'view') if row['paused']]
    app.quit()


def user_files(case):
    """Every file outside the engine's own data."""
    return {name for name in listing(case.root)
            if name.startswith(('home', 'tmp', 'run', SECRET_FOLDER)) or '.org.chromium.' in name}


def sent_until_it_stops(held, app):
    """How much of a large response was sent when its open connection takes nothing more."""
    deadline = time.monotonic() + WAIT
    before = 0
    while True:
        time.sleep(1)
        sent = held.sent
        assert app.process.poll() is None, 'the app ended while its question was open'
        assert not held.given_up.is_set(), f'the connection ended after {sent} bytes'
        if sent and sent == before:
            return sent
        assert time.monotonic() < deadline, f'still sending after {WAIT} seconds: {sent} bytes'
        before = sent


def early_reports(app, other):
    """Reports of received bytes or of a file, with everything that the app has said until now."""
    app.answers(other)  # Its answer comes after all that, and waiting for it collects the rest.
    return [row for row in app.seen('update', 'view') if row['received'] or row['path']]


def question_open(ending):
    """Until the app answers there is no file anywhere, and the server cannot send everything."""
    def run(case, app, kind):
        case.context(app)
        case.context(app, 'other', mode='memory')
        case.view(app, name='other', context='other')
        before = user_files(case)
        question = ask_later(case, app, kind)
        assert question['total'] == len(LARGE), question
        sent = sent_until_it_stops(case.held, app)
        made = user_files(case) - before
        assert not made, f'files before the answer: {made}'
        assert sent < len(LARGE), 'everything was sent before the answer'
        early = early_reports(app, 'other')
        assert not early, f'reports before the answer: {early}'
        ending(case, app, question)
        case.eventually(lambda: not case.files() or ending is saved, 'a file stayed')
        made = user_files(case) - before
        assert ending is saved or not made, f'files that nobody asked for: {made}'
        if app.process.poll() is None:
            app.answers('other')
            app.quit()
        return dict(sent=sent)
    return run


def saved(case, app, question):
    answer(app, question, save=True)
    case.downloaded(app, body=LARGE)


def refused(case, app, question):
    answer(app, question, save=False)
    app.state('view', 'canceled')
    given_up(case)


def killed(case, app, question):
    app.process.kill()
    app.process.wait()


def left_with_its_view(case, app, question):
    """The app forgot the question, but the view that it belongs to is gone."""
    app.ask('close', 'view', 'closed')
    given_up(case)
    answer(app, question, save=True)


def left_with_its_context(case, app, question):
    app.ask('close', 'view', 'closed')
    if case.mode == 'encrypted':
        app.ask('lock', 'context', 'locked')
    app.ask('release', 'context', 'released')
    given_up(case)


def left_at_the_end(case, app, question):
    app.quit()


def page_left(case, app, question):
    """Another page changes nothing for the download, as for one that runs already."""
    app.send('load', 'view', url=case.page())
    app.wait('loaded', 'view', lambda row: row['url'].endswith('kind=none'))
    answer(app, question, save=False)
    app.state('view', 'canceled')
    given_up(case)


def small_while_asked(case, app, kind):
    """A file that fits is sent completely, as if the app had answered."""
    case.context(app)
    question = ask_later(case, app, kind)
    assert question['total'] == len(BODY), question
    assert case.held.complete.wait(WAIT), 'the server could not send a small file'
    assert not case.files(), case.files().keys()
    answer(app, question, save=True)
    case.downloaded(app)
    app.quit()


def lost_while_asked(case, app, kind):
    """A connection that is lost with the question open is reported after the answer.

    Chromium first tries a few times by itself, without another question."""
    case.context(app)
    question = ask_later(case, app, kind)
    case.held.lost.set()
    app.answers('view')
    answer(app, question, save=True)
    app.state('view', 'interrupted')
    assert len(app.seen('before-download', 'view')) == 1, app.seen('before-download', 'view')
    app.answers('view')
    app.quit()


# Row 3: what a page asks the user goes to the app, on every platform.
QUESTIONS = dict(location=1 << 8, notifications=1 << 15, clipboard=1 << 4, windows=1 << 23)
SEVERAL_DOWNLOADS = 1 << 14


def page_asks(app, what):
    """Asks from a click and returns what the page was told."""
    after = len(app.events)
    app.send('script', 'view', code=f"next = '{what}'; console.log('next ' + next)")
    app.wait('console', 'view', lambda row: row['text'] == f'next {what}', after)
    app.send('click', 'view')
    said = app.wait('console', 'view', lambda row: row['text'].startswith(f'answer {what} '), after)
    asked = [row['permissions'] for row in app.events[after:] if row['event'] == 'question']
    return said['text'].split(' ', 2)[2], asked


def permission_question(how):
    def run(case, app):
        case.context(app)
        case.view(app, 'ask')
        app.ask('policy', 'view', 'policy', allowed=True, answer='save', questions=how)
        told = {}
        for what, permission in QUESTIONS.items():
            if how == 'accept' and what == 'location':
                continue  # Nobody here knows where this machine is.
            told[what], asked = page_asks(app, what)
            # Like a private window, a context that keeps nothing refuses notifications itself.
            reaches_app = how != 'none' and (what != 'notifications' or case.mode == 'encrypted')
            assert asked == ([permission] if reaches_app else []), (what, asked, told)
            assert (told[what] == 'granted') == (reaches_app and how == 'accept'), told
        if how == 'none' and case.mode == 'encrypted':
            # A question that somebody takes would wait until the view is shown.
            app.ask('hide', 'view', 'hidden')
            after = len(app.events)
            app.send('script', 'view', code="answer('notifications')")
            app.wait('console', 'view', lambda row: row['text'].startswith('answer notifications '), after)
        app.answers('view')
        app.quit()
        return told
    return run


def several_downloads(how):
    """One click starts nine downloads. All but the first need the app's permission."""
    def click(case, app, view, folder, answers):
        case.view(app, 'several', view, folder=folder)
        app.ask('policy', view, 'policy', allowed=True, answer='save', questions=answers)
        app.send('click', view)
        expected = SEVERAL if answers == 'accept' else 1
        done = set()
        while len(done) < expected:
            done.add(app.wait('update', view, lambda row: row['state'] == 'complete' and
                              row['id'] not in done)['id'])
        app.answers(view)
        assert len(app.seen('can-download', view)) == SEVERAL, app.seen('can-download', view)
        assert len(app.seen('before-download', view)) == expected, app.seen('before-download', view)
        files = case.files(folder)
        assert list(files.values()) == [BODY] * expected, {name: len(data) for name, data in files.items()}
        return [row['permissions'] for row in app.seen('question', view)]

    def run(case, app):
        case.context(app)
        asked = click(case, app, 'view', case.folder, how)
        assert asked == ([] if how == 'none' else [SEVERAL_DOWNLOADS]), asked
        # A refusal of the user counts for the site. That nobody answered does not.
        if how in ('none', 'decline'):
            assert click(case, app, 'later', case.root / 'later', 'accept') == [SEVERAL_DOWNLOADS]
        elif how == 'deny':
            assert click(case, app, 'later', case.root / 'later', 'deny') == []
        app.quit()
    return run


# Row 3: notifications and background sync, allowed by the app.
class NotificationService:
    """The user's side of a desktop notification service."""
    def __init__(self, environment):
        self.process = subprocess.Popen(
            [sys.executable, SUPPORT / 'notification_service.py'], env=environment, text=True,
            bufsize=1, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.lines = queue.Queue()
        threading.Thread(target=lambda: [self.lines.put(json.loads(line)) for line in self.process.stdout],
                         daemon=True).start()
        self.expect('ready')

    def expect(self, what, number=None):
        """Skips to the next report of this kind."""
        while True:
            try:
                row = self.lines.get(timeout=WAIT)
            except queue.Empty:
                raise AssertionError(f'the notification service saw no "{what}"') from None
            if row['event'] == what and number in (None, row['number']):
                return row

    def act(self, verb, shown, action=''):
        self.process.stdin.write(f"{verb} {shown['number']} {action}\n")


@contextmanager
def session_bus(case, daemon):
    """A private session bus, optionally with a notification service, and its full traffic."""
    log = case.evidence / 'bus.log'
    bus = subprocess.Popen(['dbus-daemon', '--session', '--nofork', '--print-address',
                            f'--address=unix:path={case.root}/bus'], stdout=subprocess.PIPE, text=True)
    processes = [bus]
    try:
        address = bus.stdout.readline().strip()
        environment = dict(os.environ, DBUS_SESSION_BUS_ADDRESS=address)
        with log.open('wb') as stream:
            processes.append(subprocess.Popen(['dbus-monitor', '--address', address],
                                              env=environment, stdout=stream))
            case.eventually(lambda: b'NameAcquired' in log.read_bytes(), 'the bus monitor did not start')
            service = None
            if daemon:
                service = NotificationService(environment)
                processes.append(service.process)
            yield address, service
    finally:
        for process in reversed(processes):
            process.terminate()
            process.wait()


def worker(app, code):
    after = len(app.events)
    app.send('script', 'view', code=WITH_WORKER % code)
    return after


def said(app, text, after=0):
    row = app.wait('console', 'view', lambda row: row['text'].startswith((text, 'refused ')), after)
    assert row['text'].startswith(text), row
    return row['text']


def allowed_site(case, app):
    case.context(app)
    app.ask('allow', 'context', 'allowed', url=f'http://{SITE}:{case.port}/')
    case.view(app)


def no_worker(case, app):
    """Stateless documents have no service workers; asking for one only fails in the page."""
    after = worker(app, "console.log('registered')")
    row = app.wait('console', 'view', lambda row: row['text'].startswith(('registered', 'refused ')), after)
    assert row['text'].startswith('refused '), row
    app.answers('view')
    return row['text']


def picture_files(root):
    return [str(path.relative_to(root)) for path in root.rglob('*')
            if path.is_file() and PNG[:8] in path.read_bytes()]


def only_text(case, shown):
    """The desktop gets the words. The site's pictures never reach the disk, not even while shown."""
    assert shown['title'] == 'probe title' and 'probe body' in shown['body'], shown
    assert not any(shown['pictures']) and '<img' not in shown['body'], shown
    temporary = listing(case.root / 'tmp')
    assert not picture_files(case.root) and not temporary, (picture_files(case.root), temporary)


def page_notification(case, app, service):
    app.send('script', 'view', code="""
        window.shown = new Notification('probe title', {tag: 'page', body: 'probe body', icon: '/icon.png'});
        for (const kind of ['show', 'click', 'close', 'error'])
          shown['on' + kind] = () => console.log('page ' + kind);""")
    said(app, 'page show')
    if service:
        shown = service.expect('shown')
        only_text(case, shown)
        service.act('click', shown)
        said(app, 'page click')
    app.send('script', 'view', code='shown.close()')
    said(app, 'page close')
    app.answers('view')
    if service:
        # A page notification can be clicked after its page has gone.
        case.view(app, name='short-lived')
        app.send('script', 'short-lived', code="new Notification('probe title', {tag: 'gone'})")
        shown = service.expect('shown')
        app.ask('close', 'short-lived', 'closed')
        service.act('click', shown)
        service.expect('closed', shown['number'])
        app.answers('view')


def worker_notification(case, app, service):
    after = worker(app, """await registration.showNotification('probe title', {tag: 'worker', body: 'probe body',
            icon: '/icon.png', image: '/image.png', actions: [{action: 'go', title: 'Go', icon: '/icon.png'}]});
        console.log('shown ' + (await registration.getNotifications()).length);""")
    said(app, 'shown 1', after)
    if service:
        shown = service.expect('shown')
        only_text(case, shown)
        service.act('click', shown)
        said(app, 'worker click worker', after)
        # Buttons are numbered from 0, apart from the notification itself.
        service.act('click', shown, next(name for name in shown['actions'] if name.isdigit()))
        said(app, 'worker button go', after)
        service.act('close', shown)
        said(app, 'worker close worker', after)
        after = worker(app, "await registration.showNotification('probe title', {tag: 'opens'});")
        service.act('click', service.expect('shown'))
        said(app, 'worker opened', after)
        app.answers('view')
    after = worker(app, """for (const each of await registration.getNotifications()) each.close();
        await registration.showNotification('second', {tag: 'second'});
        for (const each of await registration.getNotifications()) each.close();
        console.log('left ' + (await registration.getNotifications()).length);""")
    said(app, 'left 0', after)
    app.answers('view')


def outlived_notification(from_worker, daemon):
    """The profile ends while its notification is on the screen. Nobody is left who could hear of it."""
    def run(case, _app):
        if case.mode in ('stateless', 'default'):
            return 'has no notifications, or never ends'
        with session_bus(case, daemon) as (address, service):
            app = case.start(address)
            case.context(app, 'other', mode='memory', profile='other')
            case.view(app, name='other', context='other')
            allowed_site(case, app)
            if from_worker:
                after = worker(app, "await registration.showNotification('probe title', {tag: 'worker'});"
                                    "console.log('shown ' + (await registration.getNotifications()).length)")
                said(app, 'shown 1', after)
            else:
                app.send('script', 'view', code="window.shown = new Notification('probe title', {tag: 'page'});"
                                                "shown.onshow = () => console.log('page show')")
                said(app, 'page show')
            shown = service.expect('shown') if service else None
            app.ask('close', 'view', 'closed')
            if case.mode == 'encrypted':
                app.ask('lock', 'context', 'locked')
            app.ask('release', 'context', 'released')
            app.ask('settle', 'other', 'settled')
            if service:  # The desktop may still show it for a moment.
                service.act('click', shown)
            app.answers('other')
            app.quit()
    run.starts_itself = True
    return run


def notification_case(show, daemon):
    def run(case, _app):
        with session_bus(case, daemon) as (address, service):
            app = case.start(address)
            allowed_site(case, app)
            if case.mode in ('stateless', 'default') and show is worker_notification:
                result = no_worker(case, app)
            elif case.mode in ('stateless', 'default'):
                result = None
                app.send('script', 'view', code="console.log('permission ' + Notification.permission)")
                app.wait('console', 'view', lambda row: row['text'].startswith('permission '))
            else:
                result = show(case, app, service)
            app.quit()
        profiles = [str(path.relative_to(case.root)) for path in case.root.rglob('Preferences')]
        assert not profiles, f'a Chrome profile appeared: {profiles}'
        return dict(result=result)
    run.starts_itself = True
    return run


def background_sync(case, app):
    allowed_site(case, app)
    if case.mode in ('stateless', 'default'):
        result = no_worker(case, app)
    else:
        after = worker(app, "await registration.sync.register('probe');")
        result = said(app, 'worker sync probe', after)
        app.answers('view')
    app.quit()
    return dict(result=result)


def other_services(case, app):
    """Services with the same dependencies as downloads. They need not work, only not crash."""
    allowed_site(case, app)
    if case.mode in ('stateless', 'default'):
        result = no_worker(case, app)
    else:
        after = worker(app, """
            const settle = promise => promise.then(() => 'done', error => error.name);
            registration.backgroundFetch.fetch('probe', ['/page?kind=none'], {title: 'probe'})
                .catch(() => null);  // Alloy never answers this one.
            const pushed = await settle(registration.pushManager.subscribe({userVisibleOnly: true}));
            console.log('settled push ' + pushed);""")
        result = said(app, 'settled ', after)
    case.view(app, name='other')
    app.send('script', 'view', code=f"fetch('/{SECRET_PATH}/bytes', {{keepalive: true, method: 'POST', body: 'x'}})")
    app.answers('view')
    app.ask('close', 'view', 'closed')
    app.answers('other')
    app.quit()
    return dict(result=result)


# Row 4: what a finished download leaves behind.
def app_clipboard(case, app):
    """Text, HTML and pictures go both ways between pages and the desktop that the app stands for."""
    def encoded(content):
        return {name: base64.b64encode(data).decode() for name, data in content.items()}

    def pasted():
        after = len(app.events)
        app.send('ctrl', 'view', key='V')
        row = app.wait('console', 'view', lambda row: row['text'].startswith('pasted '), after)
        return json.loads(row['text'][len('pasted '):])

    def copied(after):
        content = app.wait('copied', 'app', after=after)['content']
        return {name: base64.b64decode(data) for name, data in content.items()}
    case.context(app)
    case.view(app, 'clipboard')
    app.send('click', 'view')
    app.answers('view')
    # Without the app a copy stays inside, and the desktop can't be told about.
    app.send('ctrl', 'view', key='C')
    assert pasted()['text'] == 'own words' and not app.ask(
        'desktop-copy', 'app', 'desktop-copy', check=False, content=encoded({'text/plain': b'lost'}))['ok']
    app.ask('clipboard', 'app', 'clipboard', connected=True)
    assert pasted()['text'] == '', 'the copy from before is not on the desktop'
    after = len(app.events)
    app.send('ctrl', 'view', key='C')
    content = copied(after)
    assert content['text/plain'] == b'own words' and b'<b' in content['text/html'], content
    assert case.page() not in str(content) and SITE not in str(content), content
    assert pasted()['text'] == 'own words'
    after = len(app.events)
    app.send('script', 'view', code="picture().catch(error => console.log('refused ' + error))")
    assert copied(after)['image/png'].startswith(PNG[:8])
    assert pasted()['picture'] == ['image/png', 9]
    app.ask('desktop-copy', 'app', 'desktop-copy', content=encoded(
        {'text/plain': 'Grüße'.encode(), 'text/html': '<i>Grüße</i>'.encode()}))
    row = pasted()
    assert row['text'] == 'Grüße' and '<i>Grüße</i>' in row['html'] and not row['picture'], row
    app.ask('desktop-copy', 'app', 'desktop-copy', content=encoded({'image/png': PNG}))
    row = pasted()
    assert row['picture'] == ['image/png', 64] and not row['text'], row
    app.ask('clipboard', 'app', 'clipboard', connected=False)
    row = pasted()
    assert not row['text'] and not row['picture'], row
    app.answers('view')
    app.ask('clipboard', 'app', 'clipboard', connected=True)  # Ends with the browser.
    app.quit()


SLOW_DISK = """
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdlib.h>
#include <unistd.h>
static void wait_for_the_disk(void) {
  const char* slow = getenv("SLOW_DISK");
  if (slow && !access(slow, F_OK)) usleep(100000);
}
#define SLOW(name) int name(int fd) { \\
  static int (*real)(int); if (!real) real = (int (*)(int))dlsym(RTLD_NEXT, #name); \\
  wait_for_the_disk(); return real(fd); }
SLOW(fsync)
SLOW(fdatasync)
"""


def saved_at_the_end(how):
    """What a page has stored is there again after an orderly end, however slow the disk is."""
    def run(case, _app):
        if case.mode != 'encrypted':
            return 'keeps nothing'
        source, shim, slow = (case.root / name for name in ('slow.c', 'slow.so', 'slow'))
        source.write_text(SLOW_DISK)
        subprocess.run(['gcc', '-shared', '-fPIC', '-o', shim, source, '-ldl'], check=True, capture_output=True)
        extra = {'LD_PRELOAD': str(shim), 'SLOW_DISK': str(slow)}
        app = case.start(extra=extra)
        case.context(app)
        case.view(app)
        # The page hears that the database has the value, so it counts on it.
        app.send('script', 'view', code="""const asked = indexedDB.open('stone');
            asked.onupgradeneeded = () => asked.result.createObjectStore('stones').put('kept', 'stone');
            asked.onsuccess = () => console.log('stored')""")
        said(app, 'stored')
        app.send('script', 'view', code="""document.cookie = 'stone=kept; max-age=86400';
            localStorage.stone = 'kept'; console.log('has ' + document.cookie)""")
        said(app, 'has stone=kept')
        slow.touch()
        result = None
        if how == 'lock':
            result = app.ask('lock', 'context', 'locked', check=False)['ok']
            slow.unlink()
            app.quit()
        else:
            app.quit()
            slow.unlink()
        app = case.start()
        case.context(app)
        case.view(app)
        app.send('script', 'view', code="""indexedDB.open('stone').onsuccess = event => {
            const all = event.target.result, read = all.objectStoreNames.length &&
                all.transaction('stones').objectStore('stones').get('stone');
            const tell = value => console.log('kept ' + JSON.stringify(
                [document.cookie, localStorage.stone || '', value || '']));
            if (read) read.onsuccess = () => tell(read.result); else tell(''); }""")
        kept = json.loads(said(app, 'kept ')[len('kept '):])
        app.quit()
        assert kept == ['stone=kept', 'kept', 'kept'], (kept, result)
        assert result in (None, True), result
    run.starts_itself = True
    return run


def folder_upload(case, app):
    """The app chooses the folder. The page gets its files, and no Chrome window asks once more."""
    source = case.root / 'upload'
    (source / 'inner').mkdir(parents=True)
    (source / 'one.txt').write_text('first')
    (source / 'inner/two.txt').write_text('second')
    case.context(app)
    case.view(app, 'folder')
    app.send('click', 'view')
    assert app.wait('file-dialog', 'view')['folder']
    app.answers('view')
    app.ask('upload', 'view', 'upload', path=str(source))
    app.send('click', 'view')
    row = app.wait('console', 'view', lambda row: row['text'].startswith('chosen '))
    chosen = json.loads(row['text'][len('chosen '):])
    assert chosen == {'upload/one.txt': 'first', 'upload/inner/two.txt': 'second'}, chosen
    app.answers('view')
    app.quit()


def observer_outlives_profile(case, _app):
    """The lists arrive only after the profile has ended. Its observer hears nothing and can be removed."""
    data = case.root / 'lists-for-probe'
    shutil.copytree(REPO / 'tools/testdata/alloy-data', data)
    text, = (data / 'lists/components').glob('*/list.txt')
    rules = text.read_bytes()
    text.unlink()
    os.mkfifo(text)  # Reading waits for the case.
    app = case.start(switches=[f'--alloy-data-dir={data}'])
    case.context(app)
    app.ask('observe', 'context', 'observe')
    pipe = []

    def being_read():
        with suppress(OSError):  # There is no reader yet.
            pipe.append(os.open(text, os.O_WRONLY | os.O_NONBLOCK))
        return pipe
    case.eventually(being_read, 'nobody reads the lists')
    text.unlink()
    text.write_bytes(rules)  # For whoever asks later.
    if case.mode == 'encrypted':
        app.ask('lock', 'context', 'locked')
    after = len(app.events)
    os.write(pipe[0], rules)
    os.close(pipe[0])

    def read_to_the_end():
        for each in Path(f'/proc/{app.process.pid}/fd').iterdir():
            with suppress(FileNotFoundError):  # The browser closes others meanwhile.
                if os.readlink(each) == f'{text} (deleted)':
                    return False
        return True
    case.eventually(read_to_the_end, 'the lists are still being read')
    app.ask('settle', 'app', 'settled')
    if case.mode == 'encrypted':
        case.context(app, 'other', mode='memory')
        app.ask('observe', 'other', 'observe')
        case.view(app, name='other', context='other')
        # Both observers would hear of a change on the same thread, the older one first.
        app.wait('readiness', 'other', after=after)
        app.ask('settle', 'other', 'settled')
        app.answers('other')
        assert not [row for row in app.events[after:] if (row['event'], row['name']) == ('readiness', 'context')]
    else:
        app.wait('readiness', 'context', after=after)
    app.ask('stop-observing', 'context', 'stop-observing')
    app.quit()


observer_outlives_profile.starts_itself = True


@contextmanager
def home_server(root):
    """A server with a certificate that only its owner trusts. Yields its port and the authority."""
    def openssl(*words):
        subprocess.run(['openssl', *map(str, words)], check=True, capture_output=True, cwd=root)
    openssl('req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', 30, '-subj', '/CN=Home', '-keyout', 'ca.key',
            '-out', 'ca.pem', '-addext', 'basicConstraints=critical,CA:TRUE')
    openssl('req', '-newkey', 'rsa:2048', '-nodes', '-subj', '/CN=localhost', '-keyout', 'server.key', '-out', 'server.csr')
    (root / 'server.ext').write_text('subjectAltName=DNS:localhost\nextendedKeyUsage=serverAuth\n')
    openssl('x509', '-req', '-in', 'server.csr', '-CA', 'ca.pem', '-CAkey', 'ca.key', '-CAcreateserial', '-days', 30,
            '-extfile', 'server.ext', '-out', 'server.pem')

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            self.send_response(200)
            self.send_header('Content-Type', 'text/html')
            self.end_headers()
            self.wfile.write(b'<!doctype html>home')

        def log_message(self, *_args):
            pass

    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    server.daemon_threads = True
    server.handle_error = lambda *_args: None  # The browser hangs up on a certificate it refuses.
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(root / 'server.pem', root / 'server.key')
    server.socket = tls.wrap_socket(server.socket, server_side=True, do_handshake_on_connect=False)
    thread = threading.Thread(target=server.serve_forever)
    thread.start()
    try:
        yield server.server_port, root / 'ca.pem'
    finally:
        server.shutdown()
        thread.join()
        server.server_close()


def certificate_database(case, _app):
    """HTTPS leaves no certificate database in the user's home. One that is there already counts."""
    with home_server(case.root) as (port, authority):
        url = f'https://localhost:{port}/'
        app = case.start()
        case.context(app)
        app.send('view', 'view', context='context', url=url, folder=str(case.folder))
        app.wait('load-error', 'view', lambda row: row['error'] == -202)  # ERR_CERT_AUTHORITY_INVALID
        app.quit()
        made = [name for name in listing(case.root) if Path(name).name in ('cert9.db', 'key4.db', 'pkcs11.txt')]
        assert not made and not (case.root / 'data/pki').exists() and not (case.root / 'home/.pki').exists(), made
        database = case.root / 'data/pki/nssdb'
        database.mkdir(parents=True)
        for words in (['-N', '--empty-password'], ['-A', '-n', 'Home', '-t', 'C,,', '-i', str(authority)]):
            subprocess.run(['certutil', *words, '-d', f'sql:{database}'], check=True, capture_output=True)
        app = case.start()
        case.context(app)
        app.send('view', 'view', context='context', url=url, folder=str(case.folder))
        assert app.wait('loaded', 'view', lambda row: row['url'] == url)['status'] == 200
        app.quit()


certificate_database.starts_itself = True


def traces(root, skip=()):
    """Files whose name or content names the site, the address or the saved file."""
    words = [word.encode(code) for word in (SITE, SECRET_PATH, SECRET_NAME, SECRET_FOLDER)
             for code in ('utf-8', 'utf-16-le')]
    found = {}
    for path in sorted(root.rglob('*')):
        relative = str(path.relative_to(root))
        if any(path.is_relative_to(each) for each in skip):
            continue
        content = path.read_bytes() if path.is_file() and not path.is_symlink() else b''
        hits = sorted({word.decode('utf-16-le' if b'\0' in word else 'utf-8') for word in words
                       if word in content or word in relative.encode()})
        if hits:
            found[relative] = hits
    return found


def listing(root):
    return sorted(str(path.relative_to(root)) for path in root.rglob('*') if not path.is_dir())


def leftovers(case, _app):
    with session_bus(case, daemon=False) as (address, _service):
        app = case.start(address)
        case.context(app)
        case.view(app, 'link')
        app.answers('view')
        before = listing(case.root)
        app.send('click', 'view')
        done = case.downloaded(app)
        app.answers('view')
        app.quit()
        bus = (case.evidence / 'bus.log').read_text(errors='replace')
    after = listing(case.root)
    saved = Path(done['path'])
    skip = [case.folder]
    found = traces(case.root, skip)
    result = dict(added=sorted(set(after) - set(before)), removed=sorted(set(before) - set(after)),
                  traces=found, attributes=os.listxattr(saved),
                  bus=[word for word in (SITE, SECRET_PATH, SECRET_NAME, SECRET_FOLDER) if word in bus],
                  launcher='com.canonical.Unity' in bus, files=after)
    (case.evidence / 'leftovers.json').write_text(json.dumps(result, indent=1))
    assert not found, f'readable traces: {found}'
    assert not result['attributes'] and not result['bus'] and not result['launcher'], result
    if case.mode != 'encrypted':
        extra = [name for name in result['added'] if not name.startswith((SECRET_FOLDER, 'bus'))]
        assert not [name for name in extra if name.startswith('profile')], extra
    result.pop('files')
    return result


def record_is_gone(row, site):
    """A listing that the removal itself overtakes is cancelled, as documented: ask again."""
    assert row['ok'] or row['cancelled'], row
    return row['ok'] and site not in row['domains']


def record_removed(how):
    def run(case, app):
        if case.mode != 'encrypted':
            app.quit()
            return dict(skipped='only a password profile has records')
        site = f'http://{SITE}:{case.port}/'
        case.context(app)
        if how == 'decay':
            app.ask('decay', 'context', 'decay', seconds=6)
        case.view(app, 'link')
        app.send('click', 'view')
        done = case.downloaded(app)
        assert SITE in app.ask('records', 'context', 'records')['domains']
        if how == 'delete':
            app.ask('delete', 'context', 'deleted', url=site)
        else:
            app.ask('close', 'view', 'closed')
            case.eventually(lambda: record_is_gone(app.ask('records', 'context', 'records', check=False), SITE),
                            'the record did not decay')
        assert SITE not in app.ask('records', 'context', 'records')['domains']
        assert Path(done['path']).read_bytes() == BODY, 'the saved file must stay'
        # A later download of another site starts clean and the app goes on.
        case.view(app, 'link', 'later', folder=case.root / 'later', site=OTHER)
        app.send('click', 'later')
        case.downloaded(app, 'later', folder=case.root / 'later')
        app.quit()
        case.app = app = case.start()
        case.context(app)
        assert SITE not in app.ask('records', 'context', 'records')['domains']
        app.quit()
        found = traces(case.root, [case.folder, case.root / 'later'])
        assert not found, found
        return dict(records='removed', file='kept')
    return run


SETTINGS_OK, SETTINGS_CANCELLED, SETTINGS_INVALID = range(3)  # alloy_site_settings_result_t


def record_details(case, app):
    """What the app hears about a site's record follows what the page stores, and deletion ends it."""
    if case.mode != 'encrypted':
        app.quit()
        return dict(skipped='only a password profile has records')
    site, other = (f'http://{name}:{case.port}/' for name in (SITE, OTHER))

    def ask(url=site):
        row = app.ask('details', 'context', 'details', url=url)
        return {key: row[key] for key in ('result', 'domain', 'size', 'stored', 'session') if key in row}
    case.context(app)
    nothing = dict(result=SETTINGS_OK)
    assert ask() == nothing, 'a question created a record'
    assert ask('about:blank') == dict(result=SETTINGS_INVALID)
    case.view(app)
    empty = ask()
    assert (empty['domain'], empty['stored'], empty['session']) == (SITE, 0, 0), empty
    after = len(app.events)
    app.send('script', 'view', code="""
        document.cookie = 'kept=1; max-age=1000'; document.cookie = 'also=1; max-age=1000'; document.cookie = 'brief=1';
        // Both stores compress, so the data must not repeat.
        const noise = size => { const bytes = new Uint8Array(size);
          for (let at = 0; at < size; at += 65536) crypto.getRandomValues(bytes.subarray(at, Math.min(at + 65536, size)));
          return bytes; };
        localStorage.setItem('large', Array.from(noise(1 << 20), byte => String.fromCharCode(byte)).join(''));
        const open = indexedDB.open('database');
        open.onupgradeneeded = () => open.result.createObjectStore('store').put(noise(3 << 20), 'key');
        open.onsuccess = () => { open.result.close(); console.log('stored'); };""")
    app.wait('console', 'view', lambda row: row['text'] == 'stored', after)
    deadline = time.monotonic() + WAIT
    while (full := ask())['size'] < 4 << 20:  # localStorage is saved some seconds later.
        assert time.monotonic() < deadline, full
        time.sleep(0.2)
    assert (full['stored'], full['session']) == (2, 1), full
    assert ask(other) == nothing
    app.send('second-context', 'context', second='second')
    app.wait('context', 'second')
    case.view(app, name='second-view', context='second')
    after = len(app.events)
    app.send('script', 'second-view', code="document.cookie = 'more=1'; console.log('set')")
    app.wait('console', 'second-view', lambda row: row['text'] == 'set', after)
    both = ask()
    assert (both['stored'], both['session']) == (2, 2), both  # The contexts of one profile share their cookies.
    app.quit()
    case.app = app = case.start()
    case.context(app)
    again = ask()
    assert (again['stored'], again['session']) == (2, 0) and again['size'] >= 4 << 20, again
    app.ask('delete', 'context', 'deleted', url=site)
    assert ask() == nothing
    app.quit()
    return dict(empty=empty['size'], full=full['size'])


# Row 5: contexts that download at the same time.
def side_by_side(case, app):
    names = ('first', 'second') if case.mode in ('memory', 'encrypted') else ('first',)
    for name in names:
        case.context(app, name, profile=name)
        start_held(case, app, name + '-view', context=name, folder=case.root / (name + '-files'))
    case.held.release.set()
    paths = {}
    for name in names:
        done = case.downloaded(app, name + '-view', folder=case.root / (name + '-files'))
        paths[name] = done['path']
        rows = app.seen('update', name + '-view')
        assert {row['id'] for row in rows} == {done['id']}, rows
        assert all(not row['path'] or Path(row['path']).parent.name == name + '-files' for row in rows)
        app.answers(name + '-view')
    app.quit()
    return dict(paths=len(set(paths.values())))


MENU_ID_BACK, MENU_ID_PRINT, MENU_ID_VIEW_SOURCE = 100, 131, 132


def clears_site_data(case, app):
    """A server clears the data of its site, in a frame of another site. Chromium 158 took the partition of a frame
    with a nonce for a mistake and ended the app. A credentialless frame has one, and in memory and encrypted profiles
    every frame of another site. What the frames had before and after is only noted."""
    case.context(app)
    told = {}
    for kind in ('clearing', 'clearing-nonce'):
        case.view(app, kind, name=kind)
        told[kind] = app.wait('console', kind, lambda row: row['text'].startswith('cleared '))['text']
        app.answers(kind)
    app.quit()
    return told


def view_source(case, app):
    """The page source reaches the app, and neither a file nor another program."""
    opened = case.root / 'opened'
    opener = case.root / 'bin/xdg-open'
    opener.parent.mkdir()
    opener.write_text(f'#!/bin/sh\nprintf "%s\\n" "$1" >> {opened}\nrm -f "$1"\n')
    opener.chmod(0o700)
    before = set(Path('/tmp').glob('CEFSource*'))
    case.context(app)
    case.view(app)
    items = app.ask('menu', 'view', 'menu')['items']
    source = app.ask('view-source', 'view', 'source')['text']
    app.answers('view')
    app.quit()
    assert '<title>probe</title>' in source, source[:200]
    written = opened.read_text().split() if opened.exists() else []
    written += [str(path) for path in set(Path('/tmp').glob('CEFSource*')) - before]
    assert not written, f'the page was written to {written}'
    assert MENU_ID_BACK in items and MENU_ID_PRINT in items, items
    assert MENU_ID_VIEW_SOURCE not in items, items
    return dict(items=items)


def media_links(case, app):
    """A link straight to a video or a sound loads a page. It is no error, unlike a download."""
    case.context(app)
    outcomes = {}
    with Fixtures(REPO) as fixtures:
        for name in ('film.webm', 'film.mp4', 'sound.mp3', 'film.webm?status=404', 'picture.png'):
            url, view = f'{fixtures.base}/media/{name}', name.replace('?', '-')
            app.send('view', view, context='context', url=url, folder=str(case.folder))
            app.wait('loaded', view)
            app.answers(view)
            outcomes[name] = ([row['status'] for row in app.seen('loaded', view)],
                              [row['error'] for row in app.seen('load-error', view)])
        # A view that nobody sees may put its player off, but not the end of the load.
        app.send('view', 'unseen', context='context', url=f'{fixtures.base}/title/BEFORE', folder=str(case.folder))
        app.wait('loaded', 'unseen')
        app.ask('hide', 'unseen', 'hidden')
        after = len(app.events)
        app.send('script', 'unseen', code="location.href = '/media/film.webm'")
        app.wait('loaded', 'unseen', after=after)
        app.answers('unseen')  # Whatever else it had to say about the load has come before this.
        reports = [row for row in app.events[after:] if row['name'] == 'unseen']
        outcomes['unseen'] = ([row['status'] for row in reports if row['event'] == 'loaded'],
                              [row['error'] for row in reports if row['event'] == 'load-error'])
    app.quit()
    assert outcomes == {name: ([404 if 'status' in name else 200], []) for name in outcomes}, outcomes
    return outcomes


def processor_seconds(process):
    fields = Path(f'/proc/{process}/stat').read_text().rpartition(')')[2].split()
    return (int(fields[11]) + int(fields[12])) / os.sysconf('SC_CLK_TCK')


# Chromium holds low-priority work back until its start is complete, which without
# a visible window is after three minutes. This makes it one second.
START_COMPLETES_SOON = '--enable-features=ImprovedStartupBestEffortDelay:StartupDelayFailsafeTimeout/1s'


def idle_without_folder(case, _app):
    """An app that names no folder for its data gets a browser that comes to rest."""
    app = case.start(data='no-folder', switches=[START_COMPLETES_SOON])
    case.context(app)
    case.view(app)
    time.sleep(10)
    used = processor_seconds(app.process.pid)
    time.sleep(10)
    used = processor_seconds(app.process.pid) - used
    app.answers('view')
    app.quit()
    assert used < 5, f'busy for {used} of 10 seconds with nothing to do'
    return dict(processor_seconds=used)


idle_without_folder.starts_itself = True


QUITS = {
    'at-once': None,
    'when-ready': lambda case, app: None,
    'after-a-context': lambda case, app: case.context(app),
    'with-a-page': lambda case, app: (case.context(app), case.view(app)),
    'after-the-last-view': lambda case, app: (case.context(app), case.view(app), app.ask('close', 'view', 'closed')),
}


APPS = {
    'a folder, the loop of Alloy': {},
    'no folder, the loop of Alloy': dict(data='no-folder'),
    'no folder, a loop of its own': dict(data='no-folder', extra={'PROBE_OWN_LOOP': '1'}),
}


def orderly_quits(case, _app):
    """A browser that did next to nothing ends without a crash, whatever its app gives it."""
    ended = {}
    with session_bus(case, daemon=False) as (address, _):
        for (how, act), (kind, options), bus in itertools.product(QUITS.items(), APPS.items(), (None, address)):
            what = f'{how}, {kind}, {"a" if bus else "no"} session bus'
            for _ in range(4):
                extra = dict(options.get('extra', {}), **({} if act else {'PROBE_QUIT_AT_ONCE': '1'}))
                app = case.start(bus=bus, data=options.get('data'), extra=extra)
                try:
                    if act:
                        act(case, app)
                    try:
                        app.quit() if act else app.ends()
                        ended.setdefault(what, []).append(0)
                    except (Stopped, AssertionError) as error:
                        ended.setdefault(what, []).append(str(error))
                finally:
                    app.close()
    assert not any(any(ends) for ends in ended.values()), ended
    return {what: len(ends) for what, ends in ended.items()}


orderly_quits.starts_itself = True


CASES = {
    **{f'kind-{kind}': kind_case(kind) for kind in KINDS},
    'slow-attachment': slow_case('held-attachment'),
    'slow-popup': slow_case('held-popup'),
    'app-started': app_started,
    'after-devtools': after_devtools,
    'refused-can-download': refused_first,
    'refused-before-download': refused_before('refuse'),
    'dropped-before-download': refused_before('drop'),
    **{name + suffix: run for name, check in (
        ('cancelled', cancelled), ('paused', paused), ('view-closed', view_closed),
        ('context-released', context_released), ('app-ended', app_ended),
        ('server-lost', server_lost)) for suffix, run in both_requests(check).items()},
    **{f'several-downloads-{how}': several_downloads(how) for how in ('accept', 'deny', 'decline', 'none')},
    **{f'permission-question-{how}': permission_question(how) for how in ('accept', 'deny', 'decline', 'none')},
    **{'resumed-by-itself' + suffix: run for suffix, run in both_requests(resumed_by_itself, 'dropped').items()},
    'pause-while-asked': pause_while_asked,
    'pause-taken-back': pause_taken_back,
    'pause-before-a-failed-place': pause_before_a_failed_place,
    **{f'question-open-{name}{suffix}': run for name, ending in (
        ('saved', saved), ('refused', refused), ('killed', killed), ('view-closed', left_with_its_view),
        ('context-released', left_with_its_context), ('app-ended', left_at_the_end), ('page-left', page_left))
       for suffix, run in both_requests(question_open(ending), 'large').items()},
    'question-open-small': lambda case, app: small_while_asked(case, app, 'link'),
    'question-open-small-attachment': lambda case, app: small_while_asked(case, app, 'attachment'),
    **{'question-open-server-lost' + suffix: run for suffix, run in both_requests(lost_while_asked).items()},
    'page-notification': notification_case(page_notification, daemon=False),
    'page-notification-service': notification_case(page_notification, daemon=True),
    'worker-notification': notification_case(worker_notification, daemon=False),
    'worker-notification-service': notification_case(worker_notification, daemon=True),
    **{f'outlived-{"worker" if from_worker else "page"}-notification{"-service" if daemon else ""}':
       outlived_notification(from_worker, daemon) for from_worker in (False, True) for daemon in (False, True)},
    'app-clipboard': app_clipboard,
    'folder-upload': folder_upload,
    'orderly-quits': orderly_quits,
    'slow-disk-lock': saved_at_the_end('lock'),
    'slow-disk-quit': saved_at_the_end('quit'),
    'certificate-database': certificate_database,
    'observer-outlives-profile': observer_outlives_profile,
    'background-sync': background_sync,
    'other-services': other_services,
    'leftovers': leftovers,
    'record-deleted': record_removed('delete'),
    'record-decayed': record_removed('decay'),
    'record-details': record_details,
    'side-by-side': side_by_side,
    'clears-site-data': clears_site_data,
    'view-source': view_source,
    'media-links': media_links,
    'idle-without-folder': idle_without_folder,
}


def crash_stack(text):
    """What ended the browser process: the failed check or signal and the frames below it."""
    lines = text.splitlines()
    start = next((index for index, line in enumerate(lines)
                  if 'FATAL' in line or line.startswith('Received signal')), None)
    if start is None:
        return []
    frames = [line for line in lines[start + 1:start + 40] if line.startswith('#')]
    noise = ('base::debug::', 'logging::', 'libc.so')
    return [lines[start][:200]] + [frame[:160] for frame in frames
                                  if not any(word in frame for word in noise)][:12]


def run_case(context, mode, name):
    case = Case(context, mode, name)
    run = CASES[name]
    apps = []

    def start(bus=None, **options):
        apps.append(App(case.binary, case.library, case.root, bus, **options))
        return apps[-1]

    case.start = start
    row = dict(case=name, mode=mode)
    try:
        with site_server() as (case.port, case.held):
            detail = run(case, None if name == 'leftovers' or getattr(run, 'starts_itself', False)
                         else start())
        row.update(pass_=True, detail=detail)
    except Exception as error:
        for app in apps:
            app.close()
        errors = case.root / 'stderr.log'
        text = errors.read_text(errors='replace') if errors.exists() else ''
        row.update(pass_=False, error=f'{type(error).__name__}: {error}'[:600], stack=crash_stack(text),
                   trace=traceback.format_exc()[-1200:])
    finally:
        for app in apps:
            app.close()
        (case.evidence / 'events.json').write_text(
            '\n'.join(json.dumps(event) for app in apps for event in app.events) + '\n')
        if (case.root / 'stderr.log').exists():
            shutil.copy(case.root / 'stderr.log', case.evidence / 'stderr.log')
        shutil.rmtree(case.root, ignore_errors=True)
    (case.evidence / 'result.json').write_text(json.dumps(row, indent=1) + '\n')
    print(('PASS' if row['pass_'] else 'FAIL'), name, mode,
          '' if row['pass_'] else ' | '.join([row['error'][:160], *row['stack'][:4]]), flush=True)
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    where = parser.add_mutually_exclusive_group(required=True)
    where.add_argument('--out', type=Path, help='a build in this workspace')
    where.add_argument('--sdk', type=Path, help='an unpacked SDK; needs no Chromium build')
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--case', action='append', choices=CASES)
    parser.add_argument('--mode', action='append', choices=MODES)
    parser.add_argument('--jobs', type=int, default=4)
    parser.add_argument('--platform', choices=('headless', 'x11'), default='headless',
                        help='x11 needs a display: xvfb-run -a python3 ...')
    parser.add_argument('--library', type=Path, help='run against another copy of the built runtime')
    args = parser.parse_args()
    evidence = args.evidence.resolve()
    assert evidence.is_relative_to(WORK) and Path(os.environ['TMPDIR']).resolve() == temp_path(WORK)
    evidence.mkdir(parents=True)
    library = (args.library or args.out or args.sdk / 'lib').resolve()
    binary = library / 'alloy_regular_download_probe'
    if args.sdk:
        compile_with_sdk(SUPPORT / 'regular_download_probe.cc', binary, args.sdk.resolve(), evidence)
    else:
        validate_output(WORK, args.out.resolve(), REPO)
        compile_consumer(SUPPORT / 'regular_download_probe.cc', binary, args.out.resolve(), evidence)
    context = dict(binary=binary, library=library, evidence=evidence)
    App.platform = args.platform
    names, modes = args.case or list(CASES), args.mode or list(MODES)
    with ThreadPoolExecutor(args.jobs) as pool:
        rows = list(pool.map(lambda pair: run_case(context, *pair),
                             [(mode, name) for name in names for mode in modes]))
    (evidence / 'results.json').write_text(json.dumps(rows, indent=1) + '\n')
    failed = [row for row in rows if not row['pass_']]
    print(f'{len(rows) - len(failed)} passed, {len(failed)} failed', flush=True)
    if failed:
        return 1
    print('REGULAR_DOWNLOADS_PASS', flush=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
