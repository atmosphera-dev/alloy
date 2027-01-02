#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Pages of regular off-screen views: find in page, what pages that failed leave behind, and
a page size that belongs to one view.

It uses the app and the runner of regular_devtools_probe.py. Every case runs in its own app
process. A site record and its token are read as an app reads them: with ListSiteRecords,
GetSiteRecordDetails and the preferences of the request context."""
import base64
from contextlib import contextmanager
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import math
from pathlib import Path
import socket
import ssl
import subprocess
import threading
import time
from urllib.parse import urlsplit

from profile_probe import NOISE_FUNCTION
import regular_devtools_probe as regular
from regular_download_probe import WAIT

WORD = 'needle'
TOKENS = 'profile.content_settings.exceptions.braveShieldsMetadata'
PLAIN = '<!doctype html><title>plain</title><p>plain</p>'
COOKIE = 'kept=yes; Max-Age=86400'
CACHED = ('Cache-Control', 'max-age=86400')
STRICT = ('Strict-Transport-Security', 'max-age=86400')
VISITED, UNVISITED = [255, 0, 0], [0, 255, 0]
LINKS = ('<!doctype html><style>body { margin: 0 } a { display: block; width: 200px; height: 200px }'
         ' a:link { background: #00ff00 } a:visited { background: #ff0000 }</style>')
# Answers that end in an error status: the path, the status, the body and the cookie.
STATUS_PAGES = {
    '/missing': (404, PLAIN, None),
    '/missing-empty': (404, '', None),
    '/broken-empty': (500, '', None),
    '/missing-cookie': (404, '', 'kept=404; Max-Age=86400'),
    '/broken-cookie': (500, '', 'kept=500; Max-Age=86400'),
}


class PageServer:
    """One site that can go away and come back at the same address."""

    def __init__(self, pages=None, certificate=None, port=0):
        self.pages = {'/': (200, PLAIN, None), **(pages or {})}
        self.certificate, self.port, self.server = certificate, port, None
        self.asked, self.languages = [], []  # The latter by site and path.
        self.cookies = []  # As each request named them, or None.
        self.held, self.release = threading.Event(), threading.Event()

    def start(self):
        outer = self

        class Handler(BaseHTTPRequestHandler):
            # HTTP/1.0, so no open connection outlives the server.
            def do_GET(self):
                path = urlsplit(self.path).path
                outer.asked.append(path)
                outer.cookies.append(self.headers['Cookie'])
                outer.languages.append((self.headers['Host'].split(':')[0], path,
                                        self.headers['Accept-Language']))
                if path == '/held':
                    outer.held.set()
                    outer.release.wait(WAIT)
                status, body, cookie, *headers = outer.pages.get(path, (200, PLAIN, None))
                self.send_response(status)
                if 'Content-Type' not in dict(headers):
                    self.send_header('Content-Type', 'text/html')
                self.send_header('Content-Length', str(len(body)))
                if 'Cache-Control' not in dict(headers):
                    self.send_header('Cache-Control', 'no-store')
                for name, value in headers:
                    self.send_header(name, value)
                if cookie:
                    self.send_header('Set-Cookie', cookie)
                self.end_headers()
                if path == '/half':  # The rest comes when the case says so, if anyone still wants it.
                    self.wfile.write(body[:len(body) // 2].encode())
                    outer.held.set()
                    outer.release.wait(WAIT)
                    body = body[len(body) // 2:]
                try:
                    self.wfile.write(body.encode())
                except (BrokenPipeError, ConnectionResetError):
                    pass  # A view that closed or a download that ended.

            def log_message(self, *_args):
                pass

        self.server = ThreadingHTTPServer(('127.0.0.1', self.port), Handler)
        self.server.daemon_threads = True
        self.port = self.server.server_port
        if self.certificate:
            settings = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            settings.load_cert_chain(*self.certificate)
            self.server.socket = settings.wrap_socket(self.server.socket, server_side=True)
        self.thread = threading.Thread(target=self.server.serve_forever)
        self.thread.start()
        return self

    def count(self, site, path):
        return sum((host, at) == (site, path) for host, at, _ in self.languages)

    def noise(self, site, *paths):
        """The noise value in what each request of these pages said about languages."""
        return [language.rpartition('q=')[2] for host, path, language in self.languages
                if host == site and path in paths]

    def stop(self):
        if self.server:
            self.release.set()
            self.server.shutdown()
            self.thread.join()
            self.server.server_close()
            self.server = None


@contextmanager
def serving(**options):
    server = PageServer(**options).start()
    try:
        yield server
    finally:
        server.stop()


def token_of(preferences, site):
    """The noise token that the profile keeps for a site, by its own preference, or None."""
    value = preferences
    for key in TOKENS.split('.'):
        value = (value or {}).get(key)
    found = {row['setting']['farbling_token'] for pattern, row in (value or {}).items()
             if site in pattern and 'farbling_token' in row.get('setting', {})}
    assert len(found) < 2, found
    return found.pop() if found else None


def names(preferences, site):
    """Every preference that names the site, by its path."""
    if not isinstance(preferences, (dict, list)):
        return [''] if site in str(preferences) else []
    items = preferences.items() if isinstance(preferences, dict) else enumerate(preferences)
    return [f'{key}' + (f'.{rest}' if rest else '')
            for key, value in items for rest in ([''] if site in str(key) else names(value, site))]


class Profile:
    """What the encrypted profile of a case says about a site."""

    def __init__(self, case, name='context'):
        self.case, self.name = case, name

    def visits(self):
        return self.case.app.ask('records', self.name, 'records')['visits']

    def preferences(self):
        return self.case.app.ask('preferences', self.name, 'preferences')['values']

    def site(self, site, url):
        """Record, date, token and cookies, all four as an app sees them."""
        details = self.case.app.ask('details', self.name, 'details', url=url)
        preferences = self.preferences()
        return dict(visit=self.visits().get(site), token=token_of(preferences, site),
                    cookies=details.get('stored_cookies'), named=names(preferences, site))

    def reopen(self):
        self.case.app.ask('lock', self.name, 'locked')
        self.case.app.ask('unlock', self.name, 'context')


ABORTED = -3  # net::ERR_ABORTED
RESET = -101  # net::ERR_CONNECTION_RESET
ERROR_STATUS = -379  # net::ERR_HTTP_RESPONSE_CODE_FAILURE
NOTHING = dict(visit=None, token=None, cookies=None, named=[])


def open_view(case, name, url):
    """A view on any address. The caller waits for what it expects of the page."""
    case.app.send('view', name, context='context', url=url)


def failed(case, view, url, after=0):
    return case.app.wait('load-error', view, lambda row: row['main'] and row['url'] == url, after)['code']


def until(condition):
    deadline = time.monotonic() + WAIT  # Only ends a stuck case.
    while not condition():
        assert time.monotonic() < deadline, 'it never came'
        time.sleep(0.02)


def committed(case, view, url):
    """A page or an error page is there, and its renderer has run script after the commit."""
    page = regular.Inspector(case.app, view)
    page.evaluate('new Promise(done => requestAnimationFrame(() => done(1)))', awaitPromise=True)
    return page.evaluate('location.href') in (url, 'chrome-error://chromewebdata/')


# Find in page.
def find_page(frame):
    return ('<!doctype html><title>find</title><body style="margin:0">'
            f'<p>{WORD} one</p><div style="height:5000px"></div><p id="two">{WORD} two</p>'
            f'<div style="height:5000px"></div><p id="three">{WORD} three</p>'
            '<div style="height:100px"></div>'
            f'<iframe src="{frame}" style="width:400px;height:300px"></iframe></body>')


FIND_FRAME = ('<!doctype html><body style="margin:0"><div style="height:4000px"></div>'
              f'<p id="four">{WORD} four</p><script>addEventListener("scroll", () => {{'
              ' const {top, bottom} = document.getElementById("four").getBoundingClientRect();'
              ' parent.postMessage({top, bottom, height: innerHeight}, "*"); })</script></body>')
# The match has to be inside the frame's own viewport, and that part of the frame inside the page's.
FRAME_SHOWN = '''(() => { if (!inner) return false;
  const frame = document.querySelector('iframe'), at = frame.getBoundingClientRect().top + frame.clientTop;
  return inner.top >= 0 && inner.bottom <= inner.height && at + inner.top >= 0 && at + inner.bottom <= innerHeight; })()'''


def find(case):
    """A match far down comes into view, on the page and in a frame of another site."""
    case.start()
    case.open_context()
    with serving() as server:
        case.port = server.port
        server.pages['/find'] = (200, find_page(case.url(case.other, path='/frame')), None)
        server.pages['/frame'] = (200, FIND_FRAME, None)
        open_view(case, 'view', case.url(path='/find'))
        case.loaded('view', case.url(path='/find'))
        page = regular.Inspector(case.app, 'view')
        page.evaluate('window.inner = null; addEventListener("message", e => { inner = e.data })')
        seen = []

        def step(forward, following, active, expected):
            after = len(case.app.events)
            case.app.send('find', 'view', text=WORD, forward=forward, next=following)
            row = case.app.wait('found', 'view', lambda row: row['last'] and row['active'] == active, after)
            assert row['count'] == 4, row
            # The position follows in a later frame, so wait for it. A page that never scrolls fails here.
            reached = page.evaluate(
                f'''new Promise(done => {{ let left = 120; const look = () => {{
                  const shown = id => {{ const r = document.getElementById(id).getBoundingClientRect();
                    return r.top >= 0 && r.bottom <= innerHeight; }};
                  if ({expected}) done(true); else if (--left) requestAnimationFrame(look); else done(false);
                }}; look(); }})''', awaitPromise=True)
            where = page.evaluate('({y: scrollY, inner, height: innerHeight, '
                                  'frame: document.querySelector("iframe").getBoundingClientRect().top})')
            seen.append(dict(active=active, count=row['count'], reached=reached, **where))

        step(True, False, 0, 'scrollY === 0')  # The first call only counts.
        step(True, True, 1, 'scrollY === 0')
        step(True, True, 2, "shown('two')")
        step(True, True, 3, "shown('three')")
        step(True, True, 4, FRAME_SHOWN)
        step(False, True, 3, "shown('three')")
        step(False, True, 2, "shown('two')")
        step(False, True, 1, 'scrollY < 50')
    missed = [row for row in seen if not row['reached']]
    assert not missed, dict(seen=seen)
    return dict(seen=seen)


# Pages that failed.
def free_port():
    with socket.socket() as probe:
        probe.bind(('127.0.0.1', 0))
        return probe.getsockname()[1]


def certificate(case, site):
    key, cert = case.root / 'key.pem', case.root / 'cert.pem'
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '2', '-subj', f'/CN={site}',
                    '-addext', f'subjectAltName=DNS:{site}', '-keyout', key, '-out', cert],
                   check=True, capture_output=True)
    return cert, key


def failed_pages(case):
    """A page that could not be shown leaves no record, no token and no other setting."""
    case.start()
    case.open_context()
    profile, found = Profile(case), {}
    bad, denied = (f'{name}{case.secret}.localhost' for name in ('badcert', 'denied'))
    case.app.ask('deny', 'context', 'denied', host=denied)
    with serving() as server, serving(certificate=certificate(case, bad)) as secure:
        pages = {
            'no such name': (f'typo{case.secret}.invalid', 'https://{site}/'),
            'no such name, plain': (f'plain{case.secret}.invalid', 'http://{site}/'),
            'refused connection': (f'dead{case.secret}.localhost', f'http://{{site}}:{free_port()}/'),
            'bad certificate': (bad, f'https://{{site}}:{secure.port}/'),
            'denied site': (denied, f'http://{{site}}:{server.port}/'),
            # The app takes back the request, so there is no page at all.
            'refused by the app': (f'app{case.secret}.localhost',
                                   f'http://{{site}}:{server.port}/refused-by-the-app'),
        }
        for number, (reason, (site, address)) in enumerate(pages.items()):
            url = address.format(site=site)
            open_view(case, f'view{number}', url)
            code = failed(case, f'view{number}', url)
            assert code == ABORTED or committed(case, f'view{number}', url), (reason, code)
            found[reason] = dict(code=code, **profile.site(site, url))
    assert len({row['code'] for row in found.values()}) == 5, found  # Each failed for its own reason.
    left = {reason: row for reason, row in found.items() if {**row, 'code': 0} != {**NOTHING, 'code': 0}}
    assert not left and not profile.visits(), dict(left=left, visits=profile.visits())
    return found


def waiting_page(case):
    """A site is not known to be there before it answers, so nothing is stored until then."""
    case.start()
    case.open_context()
    profile = Profile(case)
    with serving() as server:
        case.port = server.port
        url = case.url(path='/held')
        open_view(case, 'view', url)
        assert server.held.wait(WAIT)
        waiting = profile.site(case.site, url)
        server.release.set()
        case.loaded('view', url)
        loaded = profile.site(case.site, url)
        noise = server.noise(case.site, '/held')
        case.load('view', case.url(path='/'))
        noise += server.noise(case.site, '/')
    assert waiting == NOTHING, dict(waiting=waiting, languages=server.languages)
    assert loaded['token'] and loaded['visit'] != '0', loaded
    assert len(set(noise)) == 1, noise  # One token for the first request and the later ones.
    return dict(waiting=waiting, loaded=loaded, languages=server.languages)


def waiting_page_ends(case):
    """What happens to the site or to the page before the answer comes leaves nothing behind."""
    case.start()
    case.open_context()
    profile, found = Profile(case), {}

    def hold(server, name):
        server.held.clear()
        server.release.clear()
        site = f'{name}{case.secret}.localhost'
        url = f'http://{site}:{server.port}/held'
        open_view(case, name, url)
        assert server.held.wait(WAIT)
        return site, url

    with serving() as server:
        # The app stops the load.
        site, url = hold(server, 'stopped')
        case.app.send('stop', 'stopped')
        assert failed(case, 'stopped', url) == ABORTED
        found['stopped'] = profile.site(site, url)
        server.release.set()
        # The app closes the view.
        site, url = hold(server, 'left')
        case.app.ask('close', 'left', 'closed')
        found['closed'] = profile.site(site, url)
        server.release.set()
        # The profile is locked.
        site, url = hold(server, 'locked')
        case.app.ask('lock', 'context', 'locked')
        server.release.set()
        case.app.ask('unlock', 'context', 'context')
        found['locked'] = profile.site(site, url)
    left = {how: row for how, row in found.items() if row != NOTHING}
    assert not left, found
    return found


def deletion_while_loading(case, every):
    """A deletion ends a load that waits, with and without a record. Nothing of it is left."""
    case.start()
    case.open_context()
    profile, seen = Profile(case), {}
    before, old, new = (f'{name}{case.secret}.localhost' for name in ('before', 'old', 'new'))

    def outcome(server, name, site, url):
        """What the deletion says, what it leaves, and what becomes of the page that waits."""
        assert server.held.wait(WAIT)
        waiting, after = profile.site(site, url), len(case.app.events)
        verb = 'delete-all' if every else 'delete'
        answer = case.app.ask(verb, 'context', 'deleted', check=False, url=url)
        listed = sorted(profile.visits())
        server.release.set()

        def ended():
            case.app.ask('records', 'context', 'records')  # So that what has arrived is read.
            return [row for row in case.app.events if row['name'] == name and row.get('url') == url
                    and (row['event'], row.get('status'), row.get('code')) in
                    (('loaded', 200, None), ('load-error', None, ABORTED))]
        until(ended)
        seen[name] = dict(waiting=waiting, ok=answer['ok'], result=answer['result'], listed=listed, page=ended()[0]['event'],
                          later=profile.site(site, url), listed_later=sorted(profile.visits()))
        server.held.clear()
        server.release.clear()

    with serving() as server:
        for name, site in (('before', before), ('old', old)):
            url = f'http://{site}:{server.port}/'
            open_view(case, name, url)
            case.loaded(name, url)
        url = f'http://{old}:{server.port}/held'
        case.app.send('load', 'old', url=url)
        outcome(server, 'old', old, url)
        url = f'http://{before}:{server.port}/'
        if every:  # So that there is something to delete once more.
            open_view(case, 'before-again', url)
            case.loaded('before-again', url)
        url = f'http://{new}:{server.port}/held'
        open_view(case, 'new', url)
        outcome(server, 'new', new, url)
    others = [] if every else [before]
    row = seen['old']
    assert row['waiting']['token'] and row['ok'] and row['page'] == 'load-error', seen
    assert row['later'] == NOTHING and row['listed_later'] == others, seen
    row = seen['new']
    assert row['waiting'] == NOTHING and row['ok'] and row['listed'] == others, seen
    assert row['page'] == 'load-error' and row['later'] == NOTHING and row['listed_later'] == others, seen
    return seen


class Places:
    """Visits, each in a view of its own. What Alloy remembers of a site shows in the next one."""

    def __init__(self, case, plain, secure):
        self.case, self.plain, self.secure, self.number = case, plain, secure, 0
        self.goal = goal = f'http://goal{case.secret}.localhost:{plain.port}/goal'
        plain.pages.update({
            '/moved': (301, '', None, CACHED, ('Location', goal)), '/gone': (404, '', None, CACHED),
            '/part': (200, PLAIN, None, CACHED),
            '/outer': (200, f'<!doctype html><iframe src="{self.url("framed", "/part")}"></iframe>', None),
            '/links': (200, LINKS + ''.join(f'<a id="{name}" href="{self.url(name, "/moved")}"></a>'
                                            for name in ('old', 'fresh')), None),
            '/kept': (200, PLAIN, COOKIE)})
        secure.pages['/hop'] = (302, '', None, STRICT, ('Location', goal))

    def site(self, name):
        return f'{name}{self.case.secret}.localhost'

    def url(self, name, path):
        return f'http://{self.site(name)}:{self.plain.port}{path}'

    def strict(self, name, scheme='http'):
        return f'{scheme}://{name}{self.case.secret}.test:{self.secure.port}/hop'

    @contextmanager
    def view(self, url):
        self.number += 1
        name = f'visit{self.number}'
        open_view(self.case, name, url)
        self.case.app.wait('loaded', name)
        yield name
        self.case.app.ask('close', name, 'closed')

    def visit(self, url):
        """How it ended: the status, the address, and the first error of the page or a frame."""
        with self.view(url) as view:
            row = self.case.app.wait('loaded', view)
            error = next((each['code'] for each in self.case.app.events
                          if (each['event'], each['name']) == ('load-error', view)), None)
            return row['status'], row['url'], error

    # Each says whether something is remembered. The first ones also make it so. A visit that
    # failed asks no server either, so each has to end as it should.
    def cached(self, name, path, ending, through=None):
        before = self.plain.count(self.site(name), path)
        ended = self.visit(through or self.url(name, path))
        assert ended == ending, (name, ended, ending)
        return self.plain.count(self.site(name), path) == before

    def redirected(self, name):
        return self.cached(name, '/moved', (200, self.goal, None))

    def missing(self, name):
        return self.cached(name, '/gone', (404, self.url(name, '/gone'), ERROR_STATUS))

    def framed(self):
        outer = self.url('outer', '/outer')
        return self.cached('framed', '/part', (200, outer, None), through=outer)

    def upgraded(self, name):
        """Plain http to a port that only speaks TLS. The server hears of it only if the scheme was changed."""
        site = f'{name}{self.case.secret}.test'
        before = self.secure.count(site, '/hop')
        ended = self.visit(self.strict(name))
        changed = self.secure.count(site, '/hop') > before
        ending = (200, self.goal, None) if changed else (0, self.strict(name), RESET)
        assert ended == ending, (name, ended, ending)
        return changed

    def follow(self, link):
        """The user follows a link to a site that only redirects."""
        with self.view(self.url('linking', '/links')) as view:
            after = len(self.case.app.events)
            regular.Inspector(self.case.app, view).evaluate(f'document.getElementById("{link}").click()')
            self.case.app.wait('loaded', view, lambda row: row['url'].endswith('/goal'), after)

    def colours(self, settled):
        """The two links as the user sees them, once |settled| says so of the pair."""
        with self.view(self.url('linking', '/links')) as view:
            page = regular.Inspector(self.case.app, view)
            page.enable('Page')

            def look():
                picture = base64.b64decode(page.call('Page.captureScreenshot', format='png')['data'])
                return [regular.png_pixel(picture, 100, y) for y in (100, 300)]
            until(lambda: settled(look()))
            return look()

    def stored(self):
        """Cookie and localStorage of a site that has a page."""
        with self.view(self.url('kept', '/part')) as view:
            return regular.Inspector(self.case.app, view).evaluate('[document.cookie, localStorage.kept || ""]')


def secure_switches(cert):
    """The app trusts this one key, and every name under .test is this machine."""
    public = subprocess.run(['openssl', 'x509', '-in', cert, '-noout', '-pubkey'], check=True, capture_output=True)
    der = subprocess.run(['openssl', 'pkey', '-pubin', '-outform', 'der'], input=public.stdout, check=True,
                         capture_output=True)
    return ('--ignore-certificate-errors-spki-list=' + base64.b64encode(hashlib.sha256(der.stdout).digest()).decode(),
            '--host-resolver-rules=MAP *.test 127.0.0.1')


def delete(case, every, url=''):
    return case.app.ask('delete-all' if every else 'delete', 'context', 'deleted', check=False, url=url)


def deletion_without_a_record(case, every):
    """A deletion also clears what Alloy remembers in memory of a site that never got a record."""
    key = certificate(case, f'strict{case.secret}.test')
    case.start(secure_switches(key[0]))
    case.open_context()
    profile, seen = Profile(case), {}
    with serving() as plain, serving(certificate=key) as secure:
        places = Places(case, plain, secure)
        memories = {  # What is asked, and the address that is deleted for it.
            'redirect': (lambda: places.redirected('redirect'), places.url('redirect', '/')),
            'missing': (lambda: places.missing('missing'), places.url('missing', '/')),
            'framed': (places.framed, places.url('framed', '/')),
            'strict': (lambda: places.upgraded('strict'), places.strict('strict', 'https')),
            'other redirect': (lambda: places.redirected('other'), None),
            'other strict': (lambda: places.upgraded('other'), None)}
        for name, (remembered, _) in memories.items():
            seen[name] = dict(first=remembered())
            if 'strict' in name:
                places.visit(places.strict(name.replace(' strict', ''), 'https'))
            seen[name]['again'] = remembered()
        places.follow('old')
        seen['links'] = dict(before=places.colours(lambda pair: pair[0] == VISITED))
        with places.view(places.url('kept', '/kept')) as view:
            regular.Inspector(case.app, view).evaluate('localStorage.kept = "stored"')
        seen['stored'] = dict(before=places.stored())
        kept = {places.site(name) for name in ('goal', 'outer', 'linking', 'kept')}
        seen['records'] = sorted(profile.visits())
        answers = [delete(case, True)] if every else [
            delete(case, False, url) for url in (*(url for _, url in memories.values() if url), places.url('old', '/'))]
        seen['answers'] = [(row['ok'], row['result']) for row in answers]
        seen['records after'] = sorted(profile.visits())
        for name, (remembered, _) in memories.items():
            seen[name]['after'] = remembered()
        # The new visit shows that the page knows by now what was visited.
        places.follow('fresh')
        seen['links']['after'] = places.colours(lambda pair: pair[1] == VISITED)
        seen['stored']['after'] = places.stored()
    assert set(seen['records']) == kept and all(ok for ok, _ in seen['answers']), seen
    for name, (_, url) in memories.items():
        assert seen[name] == dict(first=False, again=True, after=not every and url is None), (name, seen)
    assert seen['links'] == dict(before=[VISITED, UNVISITED], after=[UNVISITED, VISITED]), seen
    assert seen['stored'] == dict(before=['kept=yes', 'stored'],
                                  after=['', ''] if every else ['kept=yes', 'stored']), seen
    assert seen['records after'] == ([] if every else seen['records']), seen
    return seen


def deletion_while_downloading(case, every):
    """A download that runs ends with its site. A file that the user has saved stays."""
    case.start()
    case.open_context()
    profile, seen = Profile(case), {}
    folder = Path(str(case.root / 'app') + '-downloads')
    folder.mkdir()
    site = f'files{case.secret}.localhost'
    with serving() as server:
        for path in ('/saved', '/half'):
            server.pages[path] = (200, path[1:] * 50000, None,
                                  ('Content-Disposition', f'attachment; filename="{path[1:]}.txt"'))
        open_view(case, 'saved', f'http://{site}:{server.port}/saved')
        assert case.app.wait('downloaded', 'saved')['ok']
        open_view(case, 'half', f'http://{site}:{server.port}/half')
        assert server.held.wait(WAIT)
        until(lambda: len(list(folder.iterdir())) == 2)
        seen['record'] = profile.visits().get(site)
        answer = delete(case, every, f'http://{site}:{server.port}/')
        seen['answer'] = (answer['ok'], answer['result'])
        server.release.set()
        seen['finished'] = case.app.wait('downloaded', 'half')['ok']
    seen['files'] = {path.name: path.stat().st_size for path in folder.iterdir()}
    assert seen == dict(record=None, answer=(True, 0), finished=False, files={'saved.txt': 250000}), seen
    return seen


def deletion_leaves_the_app(case):
    """The deletion of all sites leaves what the app declared, and its pages that have no record.
    A page with a record ends with it, whoever serves the page."""
    case.start()
    case.open_context()
    profile, seen = Profile(case), {}
    folder = Path(str(case.root / 'app') + '-downloads')
    folder.mkdir()
    sites = {name: f'{name}{case.secret}.localhost' for name in ('asset', 'file', 'framed')}
    local = case.root / 'local.html'
    stay = {'plain': 'probe-plain:page', 'blank': 'about:blank', 'local': local.as_uri()}
    assert case.app.ask('own-pages', 'context', 'own-pages')['ok']
    with serving() as server:
        local.write_text(f'<!doctype html><iframe src="http://{sites["framed"]}:{server.port}/part"></iframe>')
        half = '/half'
        server.pages[half] = (200, 'half' * 50000, None, ('Content-Disposition', 'attachment; filename="half.txt"'))
        pages = {}
        for name, url in {**stay, 'own': 'probe-app://ui/'}.items():
            open_view(case, name, url)
            case.app.wait('loaded', name, lambda row, url=url: row['url'] == url)
            pages[name] = regular.Inspector(case.app, name)
            pages[name].evaluate('window.alive = 1')
        assert server.count(sites['framed'], '/part') == 1
        case.app.send('asset', 'asset', context='context', url=f'http://{sites["asset"]}:{server.port}{half}')
        assert case.app.ask('app-download', 'blank', 'app-download', url=f'http://{sites["file"]}:{server.port}{half}')['ok']
        until(lambda: all(server.count(sites[name], half) for name in ('asset', 'file')) and list(folder.iterdir()))
        seen['records'] = sorted(profile.visits())
        seen['before'] = {name: pages[name].evaluate('[alive, frames.length]') for name in stay}
        answer = delete(case, True)
        seen['answer'] = (answer['ok'], answer['result'])
        seen['closed'] = [name for name in pages if case.app.seen('closed', name)]
        seen['after'] = {name: pages[name].evaluate('[alive, frames.length]') for name in stay}
        server.release.set()
        asset = case.app.wait('asset', 'asset')
        seen['asset'] = (asset['code'], asset['size'])
        seen['download'] = case.app.wait('downloaded', 'blank')['ok']
    seen['files'] = {path.name: path.stat().st_size for path in folder.iterdir()}
    assert seen == dict(records=['ui'], before=dict(plain=[1, 0], blank=[1, 0], local=[1, 1]), answer=(True, 0),
                        closed=['own'], after=dict(plain=[1, 0], blank=[1, 0], local=[1, 0]), asset=(0, 200000),
                        download=True, files={'half.txt': 200000}), seen
    return seen


# An app page as Wakaba has it: page://start/, without an origin of its own because of its sandbox.
# At home a web site can have the same host, http://start/.
SANDBOX = 'sandbox allow-scripts allow-forms allow-downloads allow-popups allow-popups-to-escape-sandbox'
START_POLICY = (SANDBOX + "; default-src 'none'; style-src 'unsafe-inline'; img-src page: data:; font-src page:;"
                " base-uri 'none'")
FILE_POLICY = SANDBOX + " allow-modals; base-uri 'none'"
START = '<!doctype html><title>start</title><p id="text">as it was</p>'
PICTURE = '<svg xmlns="http://www.w3.org/2000/svg" width="10" height="10"/>'


class AppPages:
    """Pages of the scheme page:, and the web site http://start/ beside them."""

    def __init__(self, case, server):
        self.case, self.app, self.server = case, case.app, server
        assert self.app.ask('own-pages', 'context', 'own-pages')['ok']
        self.web = f'http://start:{server.port}/'
        server.pages['/'] = (200, PLAIN, COOKIE)
        server.pages['/picture'] = (200, PICTURE, None, CACHED, ('Content-Type', 'image/svg+xml'))
        server.pages['/data'] = (200, 'data', None, CACHED, ('Access-Control-Allow-Origin', '*'))
        server.pages['/held'] = (200, 'late', None, ('Access-Control-Allow-Origin', '*'))

    def answer(self, url, body, policy):
        headers = {'Referrer-Policy': 'no-referrer', 'Cache-Control': 'no-store'}
        if policy:
            headers['Content-Security-Policy'] = policy
        self.app.ask('own-answer', 'context', 'own-answer', url=url, type='text/html', body=body, headers=headers)

    def open(self, name, url, body=START, policy=START_POLICY):
        """A page whose content the user has changed since."""
        self.answer(url, body, policy)
        open_view(self.case, name, url)
        self.case.loaded(name, url)
        page = regular.Inspector(self.app, name)
        page.evaluate('document.getElementById("text").textContent = "changed"; window.kept = 1')
        return page

    def look(self, name):
        """What is left of the page, over the same DevTools channel."""
        if self.app.seen('closed', name):
            return 'closed'
        return regular.Inspector(self.app, name).evaluate(
            '[document.getElementById("text").textContent, window.kept, self.origin]')

    def visit(self, name):
        """The web site, in a view that stays open, with all it can keep."""
        open_view(self.case, name, self.web)
        self.case.loaded(name, self.web)
        regular.Inspector(self.app, name).evaluate('localStorage.kept = "stored"')
        self.cached()

    def stored(self, name):
        open_view(self.case, name, self.web + 'plain')
        self.case.loaded(name, self.web + 'plain')
        left = regular.Inspector(self.app, name).evaluate('[document.cookie, localStorage.kept || ""]')
        self.app.ask('close', name, 'closed')
        return left

    def cached(self):
        """Whether the web site's picture comes from the cache."""
        before = self.server.count('start', '/picture')
        name = f'picture{len(self.app.events)}'
        open_view(self.case, name, self.web + 'picture')
        self.case.loaded(name, self.web + 'picture')
        self.app.ask('close', name, 'closed')
        return self.server.count('start', '/picture') == before

    def delete(self, every):
        answer = delete(self.case, every, self.web)
        return answer['ok'], sorted(Profile(self.case).visits())


@contextmanager
def app_pages(case):
    with serving() as server:
        # The test's server counts as one of the web, and not as part of this machine.
        case.start(('--host-resolver-rules=MAP start 127.0.0.1',
                    f'--ip-address-space-overrides=127.0.0.1:{server.port}=public'))
        case.open_context()
        yield AppPages(case, server)


CHANGED = ['changed', 1, 'null']


def app_page_alone(case):
    """Everything is deleted while only the app's sandboxed page is open. It has no record and stays as it is."""
    with app_pages(case) as pages:
        pages.open('start', 'page://start/')
        seen = dict(records=sorted(Profile(case).visits()), before=pages.look('start'))
        seen['deleted'] = pages.delete(True)
        seen['after'] = pages.look('start')
    assert seen == dict(records=[], before=CHANGED, deleted=(True, []), after=CHANGED), seen
    return seen


def app_page_same_host(case):
    """A web site with the same host goes, by both deletions, and the app's page stays as it is."""
    with app_pages(case) as pages:
        seen = {}
        pages.visit('web')  # Before the app's page, and below after it.
        pages.open('start', 'page://start/')
        for what, every in (('every site', True), ('one site', False)):
            row = seen[what] = dict(records=sorted(Profile(case).visits()), stored=pages.stored(f'look {what}'),
                                    cached=pages.cached())
            row['deleted'] = pages.delete(every)
            row['web page'] = pages.look('web' if every else 'web again')
            row['after'] = pages.look('start')
            row['cached after'] = pages.cached()
            row['stored after'] = pages.stored(f'look after {what}')
            if every:
                pages.visit('web again')
    expected = dict(records=['start'], stored=['kept=yes', 'stored'], cached=True, deleted=(True, []),
                    after=CHANGED) | {'web page': 'closed', 'cached after': False, 'stored after': ['', '']}
    assert seen == {'every site': expected, 'one site': expected}, seen
    return seen


def app_page_with_an_origin(case):
    """Without the sandbox the app's page has an origin and a record, and closes with that, as documented."""
    with app_pages(case) as pages:
        seen = {}
        for name, script in (('plain', '0'), ('storing', 'localStorage.own = "stored"')):
            page = pages.open(name, 'page://start/', policy='')
            page.evaluate(script)
            row = seen[name] = dict(before=pages.look(name), records=sorted(Profile(case).visits()))
            row['deleted'] = pages.delete(True)
            row['after'] = pages.look(name)
    expected = dict(before=['changed', 1, 'page://start'], records=['start'], deleted=(True, []), after='closed')
    assert seen == dict(plain=expected, storing=expected), seen
    return seen


def app_page_of_a_file(case):
    """A file from the disk in the same sandbox, whose own script runs and loads from a web site."""
    with app_pages(case) as pages:
        url, server = f'page://f{case.secret}/file.html', pages.server
        body = START + f"""<script>
            let ticks = 0; setInterval(() => ++ticks, 20);
            const picture = () => new Promise(done => {{ const image = new Image(); image.onload = () => done(true);
              image.onerror = () => done(false); image.src = '{pages.web}picture'; }});
            const data = () => fetch('{pages.web}data').then(answer => answer.text(), error => String(error));
            let late = 'waits'; const wait = () => {{ fetch('{pages.web}held').then(answer => answer.text())
              .then(text => late = text, () => late = 'ended'); }};
            </script>"""
        page = pages.open('file', url, body, FILE_POLICY)

        def load():
            """What the page gets, and how often the web site was asked for it."""
            before = [server.count('start', path) for path in ('/picture', '/data')]
            got = page.evaluate('Promise.all([picture(), data()])', awaitPromise=True)
            return got, [server.count('start', path) - old for path, old in zip(('/picture', '/data'), before)]
        seen = dict(first=load(), second=load())
        page.evaluate('wait()')
        assert server.held.wait(WAIT), seen
        seen['records'] = sorted(Profile(case).visits())
        seen['deleted'] = pages.delete(True)
        seen['after'] = pages.look('file')
        seen['runs'] = page.evaluate('new Promise(done => { const old = ticks; setTimeout(() => done(ticks > old), 500) })',
                                     awaitPromise=True)
        seen['again'] = load()
        seen['and cached'] = load()
        server.release.set()
        until(lambda: page.evaluate('late') != 'waits')
        late = page.evaluate('late')
    assert seen == {'first': ([True, 'data'], [1, 1]), 'second': ([True, 'data'], [0, 0]), 'records': [], 'deleted': (True, []), 'after': CHANGED,
                    'runs': True, 'again': ([True, 'data'], [1, 1]), 'and cached': ([True, 'data'], [0, 0])}, (seen, late)
    return dict(seen, late=late)


def redirects(case):
    """A site that only leads to another one has shown nothing. Each has its own noise."""
    case.start()
    case.open_context()
    profile, seen = Profile(case), {}
    with serving() as server:
        server.pages['/page'] = (200, PLAIN, None)
        for number in range(8):  # Two sites have the same value by chance, but not eight pairs.
            sites = [f'{name}{number}{case.secret}.localhost' for name in ('from', 'to')]
            target = f'http://{sites[1]}:{server.port}/page'
            path, cookie = f'/moved{number}', COOKIE if number == 7 else None
            server.pages[path] = (302, '', cookie, ('Location', target))
            view = f'view{number}'
            first = f'http://{sites[0]}:{server.port}{path}'
            open_view(case, view, first)
            case.loaded(view, target)
            after = len(case.app.events)
            case.app.send('reload', view)
            case.loaded(view, target, after)
            left, right = (profile.site(site, f'http://{site}:{server.port}/') for site in sites)
            row = dict(moved=left, page=right, moved_noise=server.noise(sites[0], path),
                       page_noise=server.noise(sites[1], '/page'))
            seen[view] = row
    for view, row in seen.items():
        assert row['page']['token'] and int(row['page']['visit']) > 0, (view, seen)
        if view == 'view7':
            assert row['moved']['visit'] is not None and row['moved']['cookies'] == 1, row
            assert not row['moved']['token'], row
        else:
            assert row['moved'] == NOTHING, (view, seen['view7'], seen)
        # The request of a page and that of its reload have the value of the one stored token.
        assert len(row['page_noise']) == 2 and len(set(row['page_noise'])) == 1, (view, row)
    assert any(row['moved_noise'][0] != row['page_noise'][0] for row in seen.values()), seen
    return seen


def download_address(case):
    """An address that becomes a file has shown no page."""
    case.start()
    case.open_context()
    profile, found = Profile(case), {}
    Path(str(case.root / 'app') + '-downloads').mkdir()
    attachment = ('Content-Disposition', 'attachment; filename="file.txt"')
    with serving() as server:
        server.pages['/plain'] = (200, 'file', None, attachment)
        server.pages['/cookie'] = (200, 'file', COOKIE, attachment)
        for name in ('plain', 'cookie'):
            site = f'{name}{case.secret}.localhost'
            url = f'http://{site}:{server.port}/{name}'
            open_view(case, name, url)
            assert case.app.wait('downloaded', name)['ok']
            found[name] = profile.site(site, url)
    assert found['plain'] == NOTHING, found
    assert found['cookie']['cookies'] == 1 and not found['cookie']['token'], found
    return found


def two_views(case):
    """Two views load a new site at once. Both show it with the one token that is stored."""
    case.start()
    case.open_context()
    profile, seen = Profile(case), []
    with serving() as server:
        for number in range(4):
            server.release.clear()
            site = f'both{number}{case.secret}.localhost'
            url = f'http://{site}:{server.port}/held'
            names_ = [f'view{number}{side}' for side in 'ab']
            urls = {name: f'{url}?{name}' for name in names_}  # The cache makes equal addresses wait.
            for name in names_:
                open_view(case, name, urls[name])
            until(lambda: len(server.noise(site, '/held')) == 2)
            server.release.set()
            for name in names_:
                case.loaded(name, urls[name])
            stored = profile.site(site, url)
            pictures = {regular.Inspector(case.app, name).evaluate(
                f"({NOISE_FUNCTION})(document.createElement('canvas'))") for name in names_}
            for name in names_:
                after = len(case.app.events)
                case.app.send('reload', name)
                case.loaded(name, urls[name], after)
            assert profile.site(site, url)['token'] == stored['token'], stored
            seen.append(dict(stored=stored, pictures=sorted(pictures), noise=server.noise(site, '/held')))
    for row in seen:
        assert row['stored']['token'] and len(row['pictures']) == 1, seen
        # The first requests may differ once, since only one of them was stored.
        first, last = row['noise'][:2], row['noise'][2:]
        assert len(set(last)) == 1 and last[0] in first, seen
    return dict(seen=seen)


def visited_before(case):
    """A site that was there before keeps its record, its date and its token when it fails."""
    case.start()
    case.open_context()
    profile = Profile(case)
    with serving() as server:
        case.port = server.port
        url = case.url(path='/')
        open_view(case, 'view', url)
        case.loaded('view', url)
        before = profile.site(case.site, url)
        assert before['token'] and int(before['visit']) > 0, before
        server.stop()
        for name in ('again', 'once-more'):
            after = len(case.app.events)
            case.app.send('load', 'view', url=url)
            failed(case, 'view', url, after)
            assert committed(case, 'view', url), name
        failing = profile.site(case.site, url)
        profile.reopen()
        assert failing == before == profile.site(case.site, url), dict(before=before, failing=failing)
    return dict(before=before)


def next_page(case):
    """The next page that loads gets a token, and the same one after the profile was locked."""
    case.start()
    case.open_context()
    profile = Profile(case)
    server = PageServer(port=free_port())
    case.port = server.port
    url = case.url(path='/')
    try:
        open_view(case, 'view', url)
        failed(case, 'view', url)
        assert committed(case, 'view', url)
        case.app.wait('loaded', 'view')  # Of the error page.
        failing = profile.site(case.site, url)
        server.start()
        case.load('view', url)
        loaded = profile.site(case.site, url)
        profile.reopen()
        unlocked = profile.site(case.site, url)
        open_view(case, 'later', url)
        case.loaded('later', url)
        later = profile.site(case.site, url)
    finally:
        server.stop()
    assert failing == NOTHING, failing
    assert loaded['token'] and loaded['token'] == unlocked['token'] == later['token'], (loaded, unlocked, later)
    return dict(loaded=loaded, later=later)


def error_status(case):
    """An error status with a page is a page. Without one it failed, and only what the site stores counts."""
    case.start()
    case.open_context()
    profile, found = Profile(case), {}
    with serving(pages=STATUS_PAGES) as server:
        for path in STATUS_PAGES:
            site = f'{path[1:]}{case.secret}.localhost'
            url = f'http://{site}:{server.port}{path}'
            view = path[1:]
            open_view(case, view, url)
            case.app.wait('loaded', view)
            assert committed(case, view, url)
            code = next((row['code'] for row in case.app.seen('load-error', view)), 0)
            found[view] = dict(code=code, **profile.site(site, url))
        profile.reopen()
        for view in STATUS_PAGES:
            site = f'{view[1:]}{case.secret}.localhost'
            found[view[1:]]['unlocked'] = profile.site(site, f'http://{site}:{server.port}/')
    page = found['missing']
    assert page['code'] == 0 and page['token'] and int(page['visit']) > 0, found
    for view in ('missing-empty', 'broken-empty'):
        assert {**found[view], 'code': 0, 'unlocked': 0} == {**NOTHING, 'code': 0, 'unlocked': 0}, found
        assert found[view]['code'] and found[view]['unlocked'] == NOTHING, found
    for view in ('missing-cookie', 'broken-cookie'):
        row = found[view]
        assert row['code'] and row['visit'] is not None and row['cookies'] == 1 and not row['token'], found
        assert row['unlocked']['cookies'] == 1, found
    return found


def failed_frame(case):
    """A frame that failed changes nothing for the page, and a frame in an error page stores nothing."""
    case.start()
    case.open_context()
    profile = Profile(case)
    dead = free_port()
    frame = f'http://{case.other}:{dead}/'
    with serving() as server:
        case.port = server.port
        server.pages['/frames'] = (200, f'<!doctype html><iframe src="{frame}"></iframe>', None)
        url = case.url(path='/frames')
        open_view(case, 'view', url)
        case.loaded('view', url)
        case.app.wait('load-error', 'view', lambda row: not row['main'] and row['url'] == frame)
        good = profile.site(case.site, url)
        framed = profile.site(case.other, frame)
        lost = f'lost{case.secret}.localhost'
        gone = f'http://{lost}:{dead}/'
        open_view(case, 'lost', gone)
        failed(case, 'lost', gone)
        assert committed(case, 'lost', gone)
        # No error page has a frame of its own, but an app can put one there. Chromium does
        # not load it, and its error page must not store anything either.
        after = len(case.app.events)
        regular.Inspector(case.app, 'lost').evaluate(f'''new Promise(done => {{
            const frame = document.createElement('iframe'); frame.onload = () => done(1);
            frame.src = {json.dumps(case.url(path='/'))}; document.body.append(frame); }})''', awaitPromise=True)
        refused = case.app.wait('load-error', 'lost', lambda row: not row['main'], after)['code']
        inside = profile.site(lost, gone)
    assert good['token'] and int(good['visit']) > 0, good
    assert framed == NOTHING and inside == NOTHING, dict(framed=framed, inside=inside)
    return dict(good=good, refused=refused)


# A page size that belongs to one view.
MARK = 100  # The width of the mark in the corner of each page, in CSS pixels.
COLORS = {'/one': 0xc00010, '/two': 0x00a020, '/three': 0x1020c0, '/held': 0x900090}
STEP_OUT, STEP_RESET, STEP_IN = range(3)  # cef_zoom_command_t
ZOOM_PREFERENCE = 'per_host_zoom_levels'


def level(percent):
    return math.log(percent / 100, 1.2)


def marked_page(path, frame=None, more=''):
    """A page that shows its size in its corner, and says whether it came from the cache."""
    return (f'<!doctype html><title>{path}</title><body style="margin:0;background:#fff">'
            f'<div style="position:absolute;left:0;top:0;width:{MARK}px;height:{MARK}px;'
            f'background:#{COLORS[path]:06x}"></div>'
            + (f'<iframe src="{frame}" style="margin-top:200px"></iframe>' if frame else '') +
            '<script>window.restored = 0; addEventListener("pageshow", e => { restored += e.persisted })</script>'
            f'{more}</body>')


SIZE_FRAME = ('<!doctype html><script>onmessage = e => '
              'parent.postMessage({size: devicePixelRatio}, "*")</script>')


class Sizes:
    """Views of one context on pages with a mark."""

    def __init__(self, case, server):
        self.case, self.app, self.server = case, case.app, server
        case.port = server.port
        frame = case.url(f'frame{case.secret}.localhost', path='/size')
        # Asked again each time, but free to wait in the back/forward cache, unlike with no-store.
        again = ('Cache-Control', 'no-cache')
        server.pages.update({path: (200, marked_page(path, frame), None, again) for path in COLORS})
        server.pages['/size'] = (200, SIZE_FRAME, None)

    def url(self, path, site=None):
        return self.case.url(site, path=path)

    def open(self, name, path, site=None, zoom=None):
        fields = dict(zoom=dict(level=level(zoom))) if zoom else {}
        self.app.send('view', name, context='context', url=self.url(path, site), **fields)
        self.case.loaded(name, self.url(path, site))
        return regular.Inspector(self.app, name)

    def set(self, name, percent):
        self.app.send('zoom', name, level=level(percent))
        self.becomes(name, percent)

    def becomes(self, name, percent):
        page = regular.Inspector(self.app, name)
        assert page.evaluate(f"""new Promise(done => {{ let left = 300; const look = () =>
            Math.abs(devicePixelRatio - {percent / 100}) < 0.001 ? done(true)
            : --left ? requestAnimationFrame(look) : done(false); look(); }})""", awaitPromise=True), \
            (name, percent, page.evaluate('devicePixelRatio'))

    def expect(self, name, percent):
        """The page, its frame of another site and the app agree on the size, without waiting for it."""
        page = regular.Inspector(self.app, name)
        seen = dict(page=page.evaluate('devicePixelRatio'),
                    app=1.2 ** self.app.ask('zoom-level', name, 'zoom-level')['level'])
        if page.evaluate('!!document.querySelector("iframe")'):
            seen['frame'] = page.evaluate("""new Promise(done => {
                addEventListener('message', e => done(e.data.size), {once: true});
                document.querySelector('iframe').contentWindow.postMessage('size', '*'); })""", awaitPromise=True)
        assert all(abs(value - percent / 100) < 0.001 for value in seen.values()), (name, percent, seen)
        return seen

    def drawn(self, name, path, percent, after):
        """Every picture of the page since `after`, so also its first, has this size."""
        self.app.wait('drawn', name, lambda row: row['color'] == COLORS[path], after)
        widths = [row['width'] for row in self.app.events[after:]
                  if (row['event'], row['name']) == ('drawn', name) and row['color'] == COLORS[path]]
        assert set(widths) == {round(MARK * percent / 100)}, (name, path, percent, widths)

    def go(self, name, path, percent, site=None, verb='load', drawn=True):
        """Another page in the view: what it draws and what it says."""
        after = len(self.app.events)
        url = self.url(path, site)
        self.app.send(verb, name, url=url)
        self.case.loaded(name, url, after)
        if drawn:
            self.drawn(name, path, percent, after)
        return self.expect(name, percent)

    def stored(self, name='context'):
        """The sizes that the profile stores for sites. In memory they are not in the preferences."""
        kept = self.app.ask('preferences', name, 'preferences')['values'].get('partition', {}).get(ZOOM_PREFERENCE, {})
        return {host: round(100 * 1.2 ** entry['zoom_level'])
                for hosts in kept.values() for host, entry in hosts.items()}


@contextmanager
def sizes(case):
    case.start()
    case.open_context()
    with serving() as server:
        yield Sizes(case, server)


def zoom_one_view(case):
    """The size stays with the view on every page, and the other view on the site keeps its own."""
    with sizes(case) as views:
        app, other, log = case.app, case.other, {}
        plain = views.open('plain', '/one')
        own = views.open('own', '/one', zoom=100)
        views.expect('own', 100)
        views.set('own', 150)
        log['first'] = views.expect('own', 150)
        log['reload'] = views.go('own', '/one', 150, verb='reload')
        log['new page'] = views.go('own', '/two', 150)
        log['new site'] = views.go('own', '/three', 150, site=other)
        for name, verb, path, site in (('back', 'back', '/two', None), ('back again', 'back', '/one', None),
                                       ('forward', 'forward', '/two', None)):
            log[name] = dict(views.go('own', path, 150, site=site, verb=verb), restored=own.evaluate('restored'))
        # A page that the view left in another size.
        views.set('own', 120)
        log['back to a changed size'] = dict(views.go('own', '/one', 120, verb='back'), restored=own.evaluate('restored'))
        views.set('own', 150)
        gone = f'http://gone{case.secret}.localhost:{free_port()}/'
        after = len(app.events)
        app.send('load', 'own', url=gone)
        failed(case, 'own', gone, after)
        assert committed(case, 'own', gone)
        log['error page'] = views.expect('own', 150)
        views.go('own', '/one', 150)
        own.send('Page.crash')
        app.wait('crashed', 'own')
        log['after a crash'] = views.go('own', '/one', 150, verb='reload')
        # The app's own commands for the size.
        app.ask('zoom-step', 'own', 'zoom-step', step=STEP_IN)
        views.becomes('own', 175)
        app.ask('zoom-step', 'own', 'zoom-step', step=STEP_RESET)
        views.becomes('own', 100)
        views.set('own', 150)
        views.expect('plain', 100)
        assert plain.evaluate('devicePixelRatio') == 1
        assert not views.stored(), views.stored()
    return log


def zoom_before_first_page(case):
    """A size set right after the view was created is that of its first picture."""
    with sizes(case) as views:
        seen = {}
        for name, percent in (('large', 150), ('small', 50), ('untouched', 100)):
            views.open(name, '/one', zoom=percent)
            views.drawn(name, '/one', percent, 0)
            seen[name] = views.expect(name, percent)
    return seen


def zoom_popup(case):
    """A popup has the mode from its first picture on, and starts at the default size."""
    with sizes(case) as views:
        app, other, seen = case.app, case.other, {}
        target = views.url('/two', other)
        keeps = case.mode != 'stateless'
        if keeps:  # The popup's site has a size of its own.
            views.open('plain', '/two', site=other)
            views.set('plain', 150)
        opener = views.open('opener', '/one', zoom=120)
        features = {'window.open': "window.open(URL)", 'noopener': "window.open(URL, '', 'noopener')",
                    'link': "{ const a = document.createElement('a'); a.href = URL; a.target = '_blank';"
                            " document.body.append(a); a.click() }"}

        def popup(view, script, url=target):
            after = len(app.events)
            view.call('Runtime.evaluate', expression=script.replace('URL', json.dumps(url)), userGesture=True)
            return app.wait('popup', view.view, after=after)['view']

        for how, script in features.items():
            name = popup(opener, script)
            case.loaded(name, target)
            views.drawn(name, '/two', 100, 0)
            seen[how] = views.expect(name, 100)
            views.set(name, 200)
            views.go(name, '/one', 200)
            views.expect('opener', 120)
            if keeps:
                views.expect('plain', 150)
        # The opener is gone before the popup has a page.
        for how in ('window.open', 'noopener'):
            leaving = views.open(f'leaving-{how}', '/one', zoom=120)
            views.server.held.clear()
            views.server.release.clear()
            held = views.url('/held', other)
            name = popup(leaving, features[how], held)
            assert views.server.held.wait(WAIT)
            app.ask('close', leaving.view, 'closed')
            views.server.release.set()
            case.loaded(name, held)
            views.drawn(name, '/held', 100, 0)
            seen[f'{how}, opener gone'] = views.expect(name, 100)
        # Without the mode a popup goes by its site, as always.
        name = popup(views.open('ordinary', '/one'), features['window.open'])
        case.loaded(name, target)
        seen['without the mode'] = views.expect(name, 150 if keeps else 100)
        assert views.stored() == ({other: 150} if case.mode == 'encrypted' else {}), views.stored()
    return seen


def zoom_off(case):
    """Turned off, the sizes of the sites count again. They were kept all the time."""
    with sizes(case) as views:
        keeps = case.mode != 'stateless'
        views.open('plain', '/one')
        views.set('plain', 150)
        views.open('own', '/one')
        views.expect('own', 150 if keeps else 100)
        case.app.ask('zoom-per-view', 'own', 'zoom-per-view', on=True)
        views.becomes('own', 100)
        views.set('own', 200)
        views.expect('plain', 150)
        case.app.ask('zoom-per-view', 'own', 'zoom-per-view', on=False)
        views.becomes('own', 150 if keeps else 100)
        views.go('own', '/two', 150 if keeps else 100)
        views.expect('plain', 150)


def zoom_default(case):
    """A view without a size of its own follows the default, one with a size keeps it."""
    with sizes(case) as views:
        def default(percent):
            assert case.app.ask('set-preference', 'context', 'set-preference', path='partition.default_zoom_level',
                                value={'x': level(percent)})['ok']
        for name in ('own', 'sized'):
            views.open(name, '/one')
        views.set('own', 150)
        for name in ('own', 'sized'):
            case.app.ask('zoom-per-view', name, 'zoom-per-view', on=True)
            views.becomes(name, 100)
        views.set('sized', 200)
        default(120)
        views.becomes('own', 120)
        views.expect('own', 120)
        views.expect('sized', 200)
        views.go('own', '/two', 120)


def zoom_by_site(case):
    """Without the mode everything is as before."""
    with sizes(case) as views:
        keeps = case.mode != 'stateless'
        views.open('first', '/one')
        views.open('second', '/one')
        views.set('second', 150)
        if keeps:
            views.becomes('first', 150)
        else:
            views.expect('first', 100)
        # Stateless, the same page comes back in another size, and the old picture may still be shown.
        views.go('second', '/one', 150 if keeps else 100, verb='reload', drawn=keeps)
        views.go('second', '/two', 150 if keeps else 100)
        views.go('second', '/three', 100, site=case.other)
        assert views.stored() == ({case.site: 150} if case.mode == 'encrypted' else {}), views.stored()
        if case.mode == 'encrypted':
            Profile(case).reopen()
            views.open('later', '/one')
            views.expect('later', 150)


def zoom_stores_nothing(case):
    """The size of a view leaves the profile as it was, also once it was locked."""
    with sizes(case) as views:
        profile = Profile(case)
        views.open('plain', '/one', site=case.other)
        views.set('plain', 120)
        views.open('own', '/one', zoom=100)
        views.go('own', '/two', 100, site=case.other)
        views.go('own', '/one', 100)

        def kept():
            return dict(visits=sorted(profile.visits()), sizes=views.stored(),
                        named=names(profile.preferences(), case.site))
        before = dict(kept(), preferences=profile.preferences())
        views.set('own', 150)
        after = dict(kept(), preferences=profile.preferences())
        assert before == after, dict(before=before, after=after)
        for path, site in (('/two', case.other), ('/one', None)):
            views.go('own', path, 150, site=site)
        assert kept() == {key: before[key] for key in kept()}, (before, kept())
        profile.reopen()
        assert kept() == {key: before[key] for key in kept()}, (before, kept())
        views.open('later', '/one')
        views.expect('later', 100)
        views.open('later-own', '/one', zoom=100)
        views.expect('later-own', 100)
        views.open('later-other', '/one', site=case.other)
        views.expect('later-other', 120)
    return dict(sizes=before['sizes'], visits=before['visits'])


ENCRYPTED = ('encrypted',)
CASES = {  # Name: the check and the modes in which its situation exists.
    'find': (find, regular.MODES),
    'failed-pages': (failed_pages, ENCRYPTED),
    'waiting-page': (waiting_page, ENCRYPTED),
    'waiting-page-ends': (waiting_page_ends, ENCRYPTED),
    'delete-while-loading': (lambda case: deletion_while_loading(case, False), ENCRYPTED),
    'delete-all-while-loading': (lambda case: deletion_while_loading(case, True), ENCRYPTED),
    'delete-without-a-record': (lambda case: deletion_without_a_record(case, False), ENCRYPTED),
    'delete-all-without-a-record': (lambda case: deletion_without_a_record(case, True), ENCRYPTED),
    'delete-while-downloading': (lambda case: deletion_while_downloading(case, False), ENCRYPTED),
    'delete-all-while-downloading': (lambda case: deletion_while_downloading(case, True), ENCRYPTED),
    'delete-all-leaves-the-app': (deletion_leaves_the_app, ENCRYPTED),
    'app-page-alone': (app_page_alone, ENCRYPTED),
    'app-page-same-host': (app_page_same_host, ENCRYPTED),
    'app-page-with-an-origin': (app_page_with_an_origin, ENCRYPTED),
    'app-page-of-a-file': (app_page_of_a_file, ENCRYPTED),
    'redirects': (redirects, ENCRYPTED),
    'download-address': (download_address, ENCRYPTED),
    'two-views': (two_views, ENCRYPTED),
    'visited-before': (visited_before, ENCRYPTED),
    'next-page': (next_page, ENCRYPTED),
    'error-status': (error_status, ENCRYPTED),
    'failed-frame': (failed_frame, ENCRYPTED),
    'zoom-one-view': (zoom_one_view, regular.MODES),
    'zoom-before-first-page': (zoom_before_first_page, regular.MODES),
    'zoom-popup': (zoom_popup, regular.MODES),
    'zoom-off': (zoom_off, regular.MODES),
    'zoom-default': (zoom_default, ENCRYPTED),
    'zoom-by-site': (zoom_by_site, regular.MODES),
    'zoom-stores-nothing': (zoom_stores_nothing, ENCRYPTED),
}


if __name__ == '__main__':
    raise SystemExit(regular.main(CASES, 'REGULAR_PAGES_PASS', __doc__))
