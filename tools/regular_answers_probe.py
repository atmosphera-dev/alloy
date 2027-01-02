#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""What a page can read of the answers that the app itself gives with a CefResourceHandler.

It uses the app and the runner of regular_devtools_probe.py. Each case loads the same files in
a page and writes down, for each, whether it is there and whether the page can read it."""
import base64
from contextlib import contextmanager
import io
from pathlib import Path
import subprocess
import wave

import regular_devtools_probe as regular
from regular_page_probe import COOKIE, PICTURE, PLAIN, open_view, serving

SANDBOX = {'Content-Security-Policy': 'sandbox allow-scripts'}
# The functions of the page. Each says what it got: 'readable', or the error that closes it.
PAGE = '''<!doctype html><title>answers</title><p id="text">text</p><canvas width="10" height="10"></canvas><script>
const loaded = (tag, fields) => new Promise(done => { const node = Object.assign(document.createElement(tag), fields);
  node.onload = node.onloadeddata = () => done(node); node.onerror = () => done(null);
  if (!(node instanceof HTMLImageElement)) document.body.append(node); });
const reads = what => { try { return what() ? 'readable' : 'empty'; } catch (error) { return error.name; } };
const pixels = node => reads(() => { const canvas = document.createElement('canvas').getContext('2d');
  canvas.drawImage(node, 0, 0); return canvas.getImageData(0, 0, 1, 1).data.length; });
const cors = on => on ? {crossOrigin: 'anonymous'} : {};
const kinds = {
  picture: async (url, on) => { const node = await loaded('img', {...cors(on), src: url});
    return node && node.naturalWidth ? pixels(node) : 'not shown'; },
  style: async (url, on) => { const node = await loaded('link', {...cors(on), rel: 'stylesheet', href: url});
    if (!node || getComputedStyle(text).color != 'rgb(1, 2, 3)') return 'not shown';
    const seen = reads(() => node.sheet.cssRules.length); node.remove(); return seen; },
  script: async (url, on) => { window.ran = 0; await loaded('script', {...cors(on), src: url}); return ran ? 'ran' : 'did not run'; },
  module: async url => { window.ran = 0; await loaded('script', {type: 'module', src: url}); return ran ? 'ran' : 'did not run'; },
  font: url => new FontFace('own', `url(${url})`).load().then(() => 'loaded', error => error.name),
  audio: async (url, on) => await loaded('audio', {...cors(on), src: url}) ? 'plays' : 'does not play',
  video: async (url, on) => { const node = await loaded('video', {...cors(on), src: url, muted: true});
    if (!node) return 'does not play';
    await node.play(); await new Promise(done => node.requestVideoFrameCallback(done)); return pixels(node); },
  fetch: (url, on) => fetch(url, {mode: on ? 'cors' : 'no-cors'}).then(async answer =>
    [answer.type, answer.status, (await answer.text()).length > 0, answer.headers.get('X-Own'), answer.headers.get('X-Shown')],
    error => error.name),
  xhr: url => new Promise(done => { const ask = new XMLHttpRequest(); ask.open('GET', url);
    ask.onload = () => done(ask.responseText ? 'readable' : 'empty'); ask.onerror = () => done('error'); ask.send(); }),
  worker: url => new Promise(done => { try { const worker = new Worker(url); worker.onmessage = () => done('ran');
    worker.onerror = () => done('did not run'); } catch (error) { done(error.name); } }),
};
</script>'''
# A short film of a canvas that changes, recorded by the engine itself.
FILM = '''new Promise(done => { const canvas = document.querySelector('canvas'), paint = canvas.getContext('2d');
  const film = new MediaRecorder(canvas.captureStream(30), {mimeType: 'video/webm;codecs=vp8'}); let left = 20;
  film.ondataavailable = async ({data}) => { const reader = new FileReader();
    reader.onload = () => done(reader.result.split(',')[1]); reader.readAsDataURL(data); };
  const draw = () => { paint.fillStyle = left % 2 ? '#f00' : '#00f'; paint.fillRect(0, 0, 10, 10);
    --left ? setTimeout(draw, 40) : film.stop(); }; film.start(); draw(); })'''


def sound():
    """A tenth of a second of silence."""
    data = io.BytesIO()
    with wave.open(data, 'wb') as out:
        out.setnchannels(1), out.setsampwidth(2), out.setframerate(8000), out.writeframes(bytes(1600))
    return data.getvalue()


def font():
    """The smallest font of this machine."""
    files = subprocess.run(['fc-list', '-f', '%{file}\n'], capture_output=True, text=True, check=True).stdout.split('\n')
    return min((Path(name) for name in files if name.endswith('.ttf')), key=lambda path: path.stat().st_size).read_bytes()


FILES = {  # By the name of its kind: the type and the content.
    'picture': ('image/svg+xml', PICTURE.encode()),
    'style': ('text/css', b'#text { color: rgb(1, 2, 3) }'),
    'script': ('text/javascript', b'window.ran = 1'),
    'module': ('text/javascript', b'window.ran = 1; export {}'),
    'worker': ('text/javascript', b'postMessage(1)'),
    'audio': ('audio/wav', sound()),
    'fetch': ('text/plain', b'text'),
    'xhr': ('text/plain', b'text'),
}
HEADERS = {'X-Own': 'own', 'X-Shown': 'shown', 'Access-Control-Expose-Headers': 'X-Shown', 'Cache-Control': 'no-store'}


class Answers:
    """The app answers, and a page asks."""

    def __init__(self, case, server):
        self.case, self.app, self.server = case, case.app, server
        self.files = dict(FILES, font=('font/ttf', font()))
        assert self.app.ask('own-pages', 'context', 'own-pages')['ok']

    def answer(self, url, kind, data, status=200, **headers):
        self.app.ask('own-answer', 'context', 'own-answer', url=url, type=kind, body='', status=status,
                     bytes=base64.b64encode(data).decode(), headers={**HEADERS, **headers})

    def site(self, host):
        assert self.app.ask('own-site', 'context', 'own-site', host=host)['ok']

    def give(self, base, allow=None):
        """All files at this address, for every origin in `allow` or only for their own."""
        for name, (kind, data) in self.files.items():
            self.answer(base + name, kind, data, **({'Access-Control-Allow-Origin': allow} if allow else {}))

    def open(self, name, url, **headers):
        """The page, from the app or, where the app has no say, from the web."""
        self.answer(url, 'text/html', PAGE.encode(), **headers)
        open_view(self.case, name, url)
        self.case.loaded(name, url)
        page = regular.Inspector(self.app, name)
        if 'video' not in self.files:
            self.files['video'] = ('video/webm', base64.b64decode(page.evaluate(FILM, awaitPromise=True)))
        return page

    def ask(self, page, base, *kinds, cors=False):
        on = str(cors).lower()
        return {kind: page.evaluate(f'kinds.{kind}("{base}{kind}", {on})', awaitPromise=True) for kind in kinds}


@contextmanager
def answers(case):
    case.start()
    case.open_context()
    with serving() as server:
        yield Answers(case, server)


PLAIN_KINDS = ('picture', 'style', 'script', 'audio', 'video', 'fetch', 'xhr', 'font', 'module')
# A page of another origin shows and runs what it gets, but reads none of it.
CLOSED = dict(picture='SecurityError', style='SecurityError', script='ran', audio='plays', video='SecurityError',
              fetch=['opaque', 0, False, None, None], xhr='error', font='NetworkError', module='did not run')
# With the header and a request that says so, it reads, and sees the headers that the answer shows it.
CORS = dict(picture='readable', style='readable', script='ran', audio='plays', video='readable',
            fetch=['cors', 200, True, None, 'shown'], xhr='readable', font='loaded', module='ran')
OWN = dict(CORS, fetch=['basic', 200, True, 'own', 'shown'])


def check(seen, **expected):
    wrong = {where: {kind: value for kind, value in seen[where].items() if value != row.get(kind)}
             for where, row in expected.items() if seen[where] != row}
    assert not wrong and seen.keys() == expected.keys(), wrong
    return seen


def sandboxed(case):
    """An app page without an origin: what is beside it is of another origin, as for a page of the web."""
    with answers(case) as app:
        page = app.open('view', 'page://start/', **SANDBOX)
        no_fetch = dict(fetch='TypeError')  # This scheme was registered without it.
        app.give('page://start/')
        app.give('page://start/null/', 'null')
        check(seen := dict(beside=app.ask(page, 'page://start/', *PLAIN_KINDS),
                           header=app.ask(page, 'page://start/null/', *PLAIN_KINDS, cors=True),
                           without=app.ask(page, 'page://start/', 'picture', 'style', 'fetch', cors=True)),
              beside=dict(CLOSED, **no_fetch), header=dict(CORS, **no_fetch), without=dict(picture='not shown', style='not shown', fetch='TypeError'))
    return seen


def own_origin(case):
    """An app page with an origin reads what is its own, but not what another host of the app says."""
    with answers(case) as app:
        page = app.open('view', 'probe-app://start/')
        for base, allow in (('probe-app://start/', None), ('probe-app://other/', None), ('probe-app://other/any/', '*')):
            app.give(base, allow)
        check(seen := dict(own=app.ask(page, 'probe-app://start/', *PLAIN_KINDS, 'worker'),
                           other=app.ask(page, 'probe-app://other/', *PLAIN_KINDS),
                           header=app.ask(page, 'probe-app://other/any/', *PLAIN_KINDS, cors=True)),
              own=dict(OWN, worker='ran'), other=CLOSED, header=CORS)
    return seen


def allowed_origin(case):
    """What the app opened with CefAddCrossOriginWhitelistEntry stays readable, with and without CORS."""
    with answers(case) as app:
        page = app.open('view', 'probe-app://start/')
        app.give('probe-app://other/')
        app.give('probe-app://other/again/')  # A module runs once for each address.
        assert app.app.ask('allow', 'context', 'allow', origin='probe-app://start', scheme='probe-app', host='other')['ok']
        check(seen := dict(plain=app.ask(page, 'probe-app://other/', *PLAIN_KINDS),
                           cors=app.ask(page, 'probe-app://other/again/', *PLAIN_KINDS, cors=True)), plain=OWN, cors=OWN)
    return seen


def redirected(case):
    """Redirects that the app answers: only the own origin stays readable, and not after a way around."""
    with answers(case) as app:
        page = app.open('view', 'probe-app://start/')
        app.give('probe-app://start/')
        app.give('probe-app://other/')
        to = lambda url, target: app.answer(url, 'text/plain', b'', 302, Location=target)
        for kind in PLAIN_KINDS:
            to(f'probe-app://start/within/{kind}', f'probe-app://start/{kind}')
            to(f'probe-app://start/away/{kind}', f'probe-app://other/{kind}')
            to(f'probe-app://start/around/{kind}', f'probe-app://other/back/{kind}')
            to(f'probe-app://other/back/{kind}', f'probe-app://start/{kind}')
        kinds = ('picture', 'style', 'script')
        part = lambda row: {kind: row[kind] for kind in kinds}
        check(seen := {where: app.ask(page, f'probe-app://start/{where}/', *kinds) for where in ('within', 'away', 'around')},
              within=part(OWN), away=part(CLOSED), around=part(CLOSED))
    return seen


def like_the_web(case):
    """An answer that the app gives for an address of the web is like the one that the web gives."""
    with answers(case) as app:
        web, asked = f'http://web{case.secret}.localhost:{app.server.port}/', f'http://app{case.secret}.localhost/'
        home = f'http://{case.site}:{app.server.port}/home'
        app.site(f'app{case.secret}.localhost')
        app.server.pages['/home'] = (200, PAGE, None)
        open_view(case, 'view', home)
        case.loaded('view', home)
        page = regular.Inspector(case.app, 'view')
        names = ('picture', 'style', 'script', 'module', 'fetch', 'xhr')  # Text, which the server can send.
        for part, allow in (('', None), ('any/', '*')):
            app.files = {name: FILES[name] for name in names}
            app.give(asked + part, allow)
            for name in names:
                kind, data = FILES[name]
                more = {**HEADERS, **({'Access-Control-Allow-Origin': allow} if allow else {}), 'Content-Type': kind}
                app.server.pages[f'/{part}{name}'] = (200, data.decode(), None, *more.items())
        look = lambda base: dict(plain=app.ask(page, base, *names), header=app.ask(page, base + 'any/', *names, cors=True),
                                 without=app.ask(page, base, *names, cors=True))
        seen = dict(web=look(web), app=look(asked))
    part = lambda row: {kind: row[kind] for kind in names}
    assert (seen['web']['plain'], seen['web']['header']) == (part(CLOSED), part(CORS)), seen['web']
    assert seen['app'] == seen['web'], seen
    return seen


WORKER = '''addEventListener('install', event => skipWaiting());
addEventListener('activate', event => event.waitUntil(clients.claim()));
addEventListener('fetch', event => event.respondWith(fetch(event.request)));'''


def service_worker(case):
    """A page whose service worker passes everything on reads its own, and of the app only what it may."""
    with answers(case) as app:
        home, asked = f'http://{case.site}:{app.server.port}/', f'http://app{case.secret}.localhost/'
        app.site(f'app{case.secret}.localhost')
        script = ('Content-Type', 'text/javascript')
        app.server.pages.update({'/home': (200, PAGE, None), '/worker.js': (200, WORKER, None, script),
                                 '/picture': (200, PICTURE, None, ('Content-Type', 'image/svg+xml')),
                                 '/style': (200, FILES['style'][1].decode(), None, ('Content-Type', 'text/css')),
                                 '/script': (200, FILES['script'][1].decode(), None, script)})
        open_view(case, 'view', home + 'home')
        case.loaded('view', home + 'home')
        page = regular.Inspector(case.app, 'view')
        assert page.evaluate('''navigator.serviceWorker.register('/worker.js').then(() => new Promise(done => {
            const look = () => navigator.serviceWorker.controller ? done(true) : setTimeout(look, 20); look(); }))''',
                             awaitPromise=True)
        app.give(asked)
        app.give(asked + 'any/', '*')
        kinds = ('picture', 'style', 'script')
        part = lambda row: {kind: row[kind] for kind in kinds}
        check(seen := dict(own=app.ask(page, home, *kinds), app=app.ask(page, asked, *kinds),
                           header=app.ask(page, asked + 'any/', *kinds, cors=True)),
              own=part(OWN), app=part(CLOSED), header=part(CORS))
    return seen


def cookies(case):
    """Which requests of a page take the cookies of another site along: only those that ask for it."""
    with answers(case) as app:
        # One site, two origins: SameSite has no say here.
        home, other = (f'http://{name}.{case.site}:{app.server.port}/' for name in ('home', 'other'))
        app.server.pages.update({'/home': (200, PAGE, None), '/cookie': (200, PLAIN, COOKIE)})
        for name, url in (('other', other + 'cookie'), ('view', home + 'home')):
            open_view(case, name, url)
            case.loaded(name, url)
        page = regular.Inspector(case.app, 'view')
        seen = {}
        for credentials in ('omit', 'same-origin', 'include'):
            page.evaluate(f'fetch("{other}{credentials}", {{mode: "no-cors", credentials: "{credentials}"}}).then(() => 1)',
                          awaitPromise=True)
            seen[credentials] = app.server.cookies[-1]
    assert seen == {'omit': None, 'same-origin': None, 'include': 'kept=yes'}, seen
    return seen


CASES = {  # Name: the check and the modes in which its situation exists.
    'sandboxed': (sandboxed, regular.MODES),
    'own-origin': (own_origin, regular.MODES),
    'allowed-origin': (allowed_origin, regular.MODES),
    'redirected': (redirected, regular.MODES),
    'like-the-web': (like_the_web, regular.MODES),
    'service-worker': (service_worker, ('memory', 'encrypted')),
    'cookies': (cookies, ('memory', 'encrypted')),
}


if __name__ == '__main__':
    raise SystemExit(regular.main(CASES, 'REGULAR_ANSWERS_PASS', __doc__))
