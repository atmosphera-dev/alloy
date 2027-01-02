#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Pages of regular off-screen views: find in page, and what pages that failed leave behind.

It uses the app and the runner of regular_devtools_probe.py. Every case runs in its own app
process. A site record and its token are read as an app reads them: with ListSiteRecords,
GetSiteRecordDetails and the preferences of the request context."""
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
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
        self.held, self.release = threading.Event(), threading.Event()

    def start(self):
        outer = self

        class Handler(BaseHTTPRequestHandler):
            # HTTP/1.0, so no open connection outlives the server.
            def do_GET(self):
                path = urlsplit(self.path).path
                outer.asked.append(path)
                outer.languages.append((self.headers['Host'].split(':')[0], path,
                                        self.headers['Accept-Language']))
                if path == '/held':
                    outer.held.set()
                    outer.release.wait(WAIT)
                status, body, cookie, *headers = outer.pages.get(path, (200, PLAIN, None))
                self.send_response(status)
                self.send_header('Content-Type', 'text/html')
                self.send_header('Content-Length', str(len(body)))
                self.send_header('Cache-Control', 'no-store')
                for name, value in headers:
                    self.send_header(name, value)
                if cookie:
                    self.send_header('Set-Cookie', cookie)
                self.end_headers()
                self.wfile.write(body.encode())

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
            f'<iframe src="{frame}" style="width:400px;height:300px"></iframe></body>')


FIND_FRAME = ('<!doctype html><body style="margin:0"><div style="height:4000px"></div>'
              f'<p id="four">{WORD} four</p><script>addEventListener("scroll", () => '
              'parent.postMessage(scrollY, "*"))</script></body>')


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
        page.evaluate('window.inner = 0; addEventListener("message", e => { inner = e.data })')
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
            where = page.evaluate('({y: scrollY, inner})')
            seen.append(dict(active=active, count=row['count'], reached=reached, **where))

        step(True, False, 0, 'scrollY === 0')  # The first call only counts.
        step(True, True, 1, 'scrollY === 0')
        step(True, True, 2, "shown('two')")
        step(True, True, 3, "shown('three')")
        step(True, True, 4, 'inner > 3000')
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
    """A deletion ends the load of a site that has a record. A site without one goes on: a first visit."""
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
    # For one site nothing is found. For all sites, those that were there are gone.
    assert row['waiting'] == NOTHING and row['ok'] == every and row['listed'] == others, seen
    assert row['page'] == 'loaded' and row['later']['token'] and int(row['later']['visit']) > 0, seen
    assert row['listed_later'] == sorted([*others, new]), seen
    return seen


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


ENCRYPTED = ('encrypted',)
CASES = {  # Name: the check and the modes in which its situation exists.
    'find': (find, regular.MODES),
    'failed-pages': (failed_pages, ENCRYPTED),
    'waiting-page': (waiting_page, ENCRYPTED),
    'waiting-page-ends': (waiting_page_ends, ENCRYPTED),
    'delete-while-loading': (lambda case: deletion_while_loading(case, False), ENCRYPTED),
    'delete-all-while-loading': (lambda case: deletion_while_loading(case, True), ENCRYPTED),
    'redirects': (redirects, ENCRYPTED),
    'download-address': (download_address, ENCRYPTED),
    'two-views': (two_views, ENCRYPTED),
    'visited-before': (visited_before, ENCRYPTED),
    'next-page': (next_page, ENCRYPTED),
    'error-status': (error_status, ENCRYPTED),
    'failed-frame': (failed_frame, ENCRYPTED),
}


if __name__ == '__main__':
    raise SystemExit(regular.main(CASES, 'REGULAR_PAGES_PASS', __doc__))
