#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""What filter lists do to real pages of regular views: advertisements that are in the
page from its beginning or come later stay hidden, on the first page of a view as on
every other one, on every start of the app, and a redirect through a tracker goes
straight to its target."""
import argparse
import base64
from contextlib import contextmanager, suppress
import fcntl
from functools import partial
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import random
import shutil
import signal
import tempfile
import threading
import time
import traceback
from urllib.parse import quote

from guest_test_support.file_watch import times_opened
from guest_test_support.sdk_compile import compile_consumer, compile_with_sdk
from regular_download_probe import App, Missing, crash_stack
from workspace import temp_path, validate_output, workspace_path

REPO = Path(__file__).resolve().parents[1]
WORK = workspace_path(REPO)
SUPPORT = REPO / 'tools/guest_test_support'
DATA = REPO / 'tools/testdata/alloy-data'
# Without a folder for its profile the default context keeps nothing on the disk.
MODES = ('default', 'disk', 'stateless', 'memory', 'encrypted')
SITE, OTHER, ADS = 'news.localhost', 'shop.localhost', 'adserver.localhost'
WRAPPER, TARGET = 'wrapper.localhost', 'target.localhost'
LISTED, OWN, PLAIN = 'listed.localhost', 'own.localhost', 'plain.localhost'  # Whole sites that a rule blocks.
AGGRESSIVE, STANDARD, ALLOW = range(3)
WAIT = 60  # Only ends a stuck case; no result depends on how long something takes.
RULES = f"""! Rules of the filter page probe
{SITE}##.site-ad
{OTHER}##.site-ad
##[data-any-ad]
##.ClassAd
###IdAd
##.LateAd
##.BesideAd
||{ADS}^*/blocked
||{LISTED}^
"""
DEBOUNCE = [{'include': [f'*://{WRAPPER}/*'], 'exclude': [], 'action': 'redirect', 'param': 'url'}]
# Each holds something from another site, and nothing of the page's own comes after it: Brave shows
# what a rule of its standard mode hides again if it, or what follows it, has something of the site.
ADVERTS = {'site': 'class="site-ad"', 'attribute': 'data-any-ad', 'class': 'class="ClassAd"', 'id': 'id="IdAd"'}


# Keeps the page's own thread busy, so it is never idle.
BUSY = """<script>const busy = new MessageChannel();
busy.port1.onmessage = () => {
  const end = performance.now() + 20; while (performance.now() < end); busy.port2.postMessage(0) };
busy.port2.postMessage(0)</script>"""
# So much change while the page is loading that Brave stops following it and looks at the page now and then.
CHURN = """<script src="/slow"></script><script>for (let i = 0; i < 3000; ++i) {
  const some = document.createElement('i'); some.id = 'churn-' + i; document.body.append(some) }</script>
<script src="/slow"></script>"""


def page(port, framed=True, before=''):
    def block(name, attributes):
        return (f'<div {attributes} data-name="{name}"><iframe width=80 height=20 '
                f'src="http://{ADS}:{port}/advert"></iframe></div>')
    frame = '<iframe id="inner" width=300 height=200 src="/inner"></iframe>' if framed else ''
    return f"""<!doctype html><meta charset=utf-8><title>probe</title><body>
<p data-name="content">Words of the page</p>{before}
{frame}<section>{block('beside', 'class="BesideAd"')}<img src="/own.png"></section>
{''.join(block(*each) for each in ADVERTS.items())}
<script>
const shown = root => Object.fromEntries([...root.querySelectorAll('[data-name]')].map(
  each => [each.dataset.name, getComputedStyle(each).display !== 'none']));
// What is still visible when the page is complete: no script of the page can be earlier than Brave's first round.
let atLoad;
addEventListener('load', () => atLoad = shown(document));
function late() {{
  const added = document.createElement('div');
  added.innerHTML = `{block('late', 'class="LateAd"')}`;
  document.body.append(added.firstChild);
}}
</script>"""


@contextmanager
def site_server():
    asked = []

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            host = self.headers['Host'].partition(':')[0]
            asked.append((host, self.path))
            port = self.server.server_port
            if self.path == '/slow':
                time.sleep(0.4)  # What comes before it in the page is parsed first, and followed.
                self.send_response(200)
                self.send_header('Content-Length', '0')
                self.end_headers()
                return
            before = {'/busy': BUSY, '/churn': CHURN}.get(self.path.partition('?')[0], '')
            body = ('<!doctype html>advert' if host == ADS else
                    page(port, framed=not self.path.startswith('/inner'), before=before)).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'text/html')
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
        yield server.server_port, asked
    finally:
        server.shutdown()
        thread.join()
        server.server_close()


def data_directory(root):
    """The lists of the repository's fixture with the rules of this probe."""
    data = root / 'lists-for-probe'
    shutil.copytree(DATA, data)
    text, = (data / 'lists/components').glob('*/list.txt')
    text.write_text(RULES)
    (data / 'lists/local-data/1/debounce.json').write_text(json.dumps(DEBOUNCE))
    return data


SIZES = (300, 60000, 8000, 25000)  # Rules in the lists of each engine: the small ones are read first.


def several_lists(data):
    """Eight lists instead of the one, four for each engine. Every list blocks something of its own."""
    components, catalog = data / 'lists/components', []
    shutil.rmtree(components)
    for number in range(2 * len(SIZES)):
        key = hashlib.sha512(b'list %d' % number).digest() * 4
        name = ''.join(chr(ord('a') + int(digit, 16)) for digit in hashlib.sha256(key).hexdigest()[:32])
        rules = (f'||list{number}-rule{rule}.invalid^' for rule in range(SIZES[number % len(SIZES)]))
        (components / name).mkdir(parents=True)
        (components / name / 'list.txt').write_text('\n'.join([f'||{ADS}^*/list{number}/', *rules]) + '\n')
        catalog.append(dict(
            uuid=f'list-{number}', title=f'List {number}', desc='', langs=[], hidden=True, default_enabled=True,
            first_party_protections=number < len(SIZES), permission_mask=0, sources=[],
            list_text_component=dict(component_id=name, base64_public_key=base64.b64encode(key).decode())))
    (data / 'lists/catalog/list_catalog.json').write_text(json.dumps(catalog))
    return [f'/list{number}/' for number in range(len(catalog))]


def ask(app, view, code):
    after = len(app.events)
    app.send('script', view, code=f"console.log('answer ' + JSON.stringify({code}))")
    row = app.wait('console', view, lambda row: row['text'].startswith('answer '), after)
    return json.loads(row['text'][len('answer '):])


def until(check, why):
    deadline = time.monotonic() + WAIT
    while not check():
        assert time.monotonic() < deadline, why
        time.sleep(0.05)


def shown(app, view, names, limit=WAIT):
    """The adverts that stay visible in the page and in its own frame. Class names are asked for after the page
    has begun, so this gives the answer time; whatever is lost stays lost."""
    deadline = time.monotonic() + limit
    while True:
        page_, inner = ask(app, view, "[shown(document), shown(document.querySelector('#inner').contentDocument)]")
        assert page_['content'] and inner['content'], ('the page itself is hidden', page_, inner)
        left = [name for name in names if page_.get(name, True)] + [
            'inner ' + name for name in names if name != 'late' and inner.get(name, True)]
        if not left or time.monotonic() > deadline:
            return left
        time.sleep(0.1)


def visit(app, view, url, after=None):
    after = len(app.events) if after is None else after
    app.send('load', view, url=url)
    app.wait('loaded', view, lambda row: row['url'] == url and row['status'] == 200, after)


def lists_ready(app, port):
    """The lists are read once per context. That a request is blocked shows it, without any hiding rule."""
    app.send('view', 'warm', context='context', url=f'http://{SITE}:{port}/warm', folder='/nowhere')
    app.wait('loaded', 'warm')
    deadline = time.monotonic() + WAIT
    count = 0
    while True:
        count += 1
        after = len(app.events)
        app.send('script', 'warm', code=f"fetch('http://{ADS}:{port}/x/blocked?{count}', {{mode: 'no-cors'}}).then("
                 f"() => console.log('ready {count} no'), () => console.log('ready {count} yes'))")
        row = app.wait('console', 'warm', lambda row: row['text'].startswith(f'ready {count} '), after)
        if row['text'].endswith('yes'):
            return
        assert time.monotonic() < deadline, 'the lists never came into effect'
        time.sleep(0.2)


@contextmanager
def held_back(path):
    """Whoever opens the file waits until the block ends, and then reads all of it. Yields whether somebody waits."""
    signal.signal(signal.SIGIO, signal.SIG_IGN)  # The kernel's way to say so.
    held = os.open(path, os.O_RDONLY)
    try:
        fcntl.fcntl(held, fcntl.F_SETLEASE, fcntl.F_WRLCK)
        yield lambda: fcntl.fcntl(held, fcntl.F_GETLEASE) != fcntl.F_WRLCK
    finally:
        os.close(held)


def early_page(mode, root, start, port, asked, data):
    """The app opens a page at once, long before the lists are read. Nothing leaves the browser until then,
    and the page is as clean as every later one."""
    text, = (data / 'lists/components').glob('*/list.txt')
    with held_back(text) as awaited:
        app = start()
        app.ask('context', 'context', 'context', mode=mode, path=str(root / 'profile'))
        app.send('view', 'view', context='context', url=f'http://{SITE}:{port}/first', folder='/nowhere')
        until(awaited, 'nobody reads the lists')
        with suppress(Missing):  # Time enough for a page that does not wait.
            raise AssertionError(app.wait('loaded', 'view', limit=4))
        assert not asked, asked
    app.wait('loaded', 'view')
    app.send('script', 'view', code=f"fetch('http://{ADS}:{port}/x/blocked', {{mode: 'no-cors'}}).then("
             "() => console.log('fetched'), () => console.log('blocked'))")
    row = app.wait('console', 'view', lambda row: row['text'] in ('fetched', 'blocked'))
    assert row['text'] == 'blocked', row
    left = shown(app, 'view', list(ADVERTS))
    assert not left, left
    app.quit()


def open_page(app, mode, root, port, before_view=lambda: None):
    app.ask('context', 'context', 'context', mode=mode, path=str(root / 'profile'))
    before_view()
    app.send('view', 'view', context='context', url=f'http://{SITE}:{port}/first', folder='/nowhere')


def opened(app, what):
    try:
        app.wait('loaded', 'view')
    except Missing:
        raise AssertionError(f'{what}: the page waits forever') from None


def blocked(app, port, path):
    after = len(app.events)
    app.send('script', 'view', code=f"fetch('http://{ADS}:{port}/x{path}', {{mode: 'no-cors'}}).then("
             f"() => console.log('{path} no'), () => console.log('{path} yes'))")
    return app.wait('console', 'view', lambda row: row['text'].startswith(f'{path} '), after)['text'].endswith('yes')


# A compiled engine in a file: what it is, what it was made from, the sum of the engine, the engine.
MAGIC, IDENTITY, SUM = b'AlloyDATSnapshot1', 64, 32


def snapshot_identity(body):
    """The identity of a whole snapshot, None for anything else."""
    start = len(MAGIC) + IDENTITY
    whole = body.startswith(MAGIC) and len(body) > start + SUM and (
        hashlib.sha256(body[start + SUM:]).digest() == body[start:start + SUM])
    return body[len(MAGIC):start] if whole else None


def snapshots(root):
    """Every compiled engine below the folder. A file that was written again is another one."""
    found = {}
    for path in root.rglob('engine[01].snapshot'):
        with suppress(FileNotFoundError):
            found[path] = (path.stat().st_ino, path.stat().st_mtime_ns, snapshot_identity(path.read_bytes()))
    return found


def compiled(root, identities=None):
    found = {path: identity for path, (_, _, identity) in snapshots(root).items()}
    return len(found) == 2 and all(found.values()) and identities in (None, found)


def at_the_load(mode, root, start, port, asked, data):
    """When the page is complete, what it was made with is hidden: also in a page that is never idle, in its frame,
    and when so much has changed that Brave no longer follows each change."""
    app = start()
    new_context(app, 'context', mode, root, strict=False)
    lists_ready(app, port)
    new_view(app, 'context', 'view', port)
    for chosen in (STANDARD, AGGRESSIVE):
        app.ask('adblock-mode', 'context', 'adblock-mode', mode=chosen)
        for number in range(15):
            path = ('plain', 'busy', 'churn')[number % 3]
            visit(app, 'view', f'http://{SITE}:{port}/{path}?{chosen}-{number}')
            page_, inner = ask(app, 'view', "[atLoad, document.querySelector('#inner').contentWindow.eval('atLoad')]")
            left = [(where, name) for where, seen in (('page', page_), ('frame', inner))
                    for name in ADVERTS if seen[name]]
            assert page_['content'] and inner['content'] and not left, (chosen, number, path, left)
    app.quit()


def every_start(mode, root, start, port, asked, data, cached=True):
    """Each start of an app with the same profile and the same lists shows the same clean page.
    A profile on the disk compiles its lists only once."""
    kept = None
    for number in (1, 2, 3):
        app = start()
        open_page(app, mode, root, port)
        opened(app, f'start {number}')
        left = shown(app, 'view', list(ADVERTS))
        assert not left, (number, left)
        assert blocked(app, port, '/blocked') and not blocked(app, port, '/allowed'), number
        if mode == 'disk' and cached:
            if kept is None:
                until(lambda: compiled(root), 'the compiled lists were never stored')
                kept = snapshots(root)
            time.sleep(1)  # Whoever writes began before the page was answered.
        app.quit()
        assert snapshots(root) == (kept or {}), (number, kept, snapshots(root))


def changed_lists(mode, root, start, port, asked, data):
    """An app that ships other lists than at its last start gets what these say, and nothing of the old ones."""
    text, = (data / 'lists/components').glob('*/list.txt')
    for number, new in enumerate((False, True, True), 1):
        if new:
            text.write_text(RULES.replace('###IdAd\n', '').replace('/blocked', '/later'))
        app = start()
        open_page(app, mode, root, port)
        opened(app, f'start {number}')
        left = shown(app, 'view', [name for name in ADVERTS if name != 'id' or not new])
        assert not left, (number, left)
        assert not new or ask(app, 'view', 'shown(document)')['id'], number
        found = [path for path in ('/blocked', '/later') if blocked(app, port, path)]
        assert found == ['/later' if new else '/blocked'], (number, found)
        if mode == 'disk':
            until(lambda: compiled(root), 'the compiled lists were never stored')
        app.quit()


def many_lists(mode, root, start, port, asked, data):
    """The files of several lists are read in any order. Still each start finds what the first one compiled."""
    paths, kept = several_lists(data), None
    for number in range(1, 7):
        app = start()
        open_page(app, mode, root, port)
        opened(app, f'start {number}')
        passed = [path for path in paths if not blocked(app, port, path)]
        assert not passed and not blocked(app, port, '/allowed'), (number, passed)
        if kept is None:
            until(lambda: compiled(root), 'the compiled lists were never stored')
            kept = snapshots(root)
        time.sleep(1)  # Whoever writes began before the page was answered.
        app.quit()
        assert snapshots(root) == kept, f'start {number} compiled the lists again'


def change_byte(place):
    def change(path):
        body = bytearray(path.read_bytes())
        body[place] ^= 1
        path.write_bytes(body)
    return change


def leave_old_cache(path):
    """What Alloy up to 0.3.5 left there."""
    path.with_suffix('.dat').write_bytes(b'compiled from other lists')
    path.unlink()


DAMAGED = {
    'cut': lambda path: path.write_bytes(path.read_bytes()[:-1]),
    'a flipped byte': change_byte(-1),
    'another identity': change_byte(len(MAGIC)),
    'empty': lambda path: path.write_bytes(b''),
    'gone': Path.unlink,
    'an old cache': leave_old_cache,
}


def damaged_cache(mode, root, start, port, asked, data):
    """Whatever is wrong with the compiled lists: they are compiled again, and the page is clean."""
    def look(name):
        app = start()
        open_page(app, mode, root, port)
        opened(app, name)
        left = shown(app, 'view', list(ADVERTS))
        assert not left and blocked(app, port, '/blocked'), (name, left)
        return app
    app = look('good')
    until(lambda: compiled(root), 'the compiled lists were never stored')
    app.quit()
    identities = {path: identity for path, (_, _, identity) in snapshots(root).items()}
    for name, damage in DAMAGED.items():
        for path in identities:
            damage(path)
        assert not compiled(root, identities), name
        app = look(name)
        until(lambda: compiled(root, identities), f'{name}: the lists were not stored again')
        app.quit()
        assert not list(root.rglob('engine[01].dat')), name
    folder, = {path.parent for path in identities}
    for path in identities:
        path.unlink()
    folder.chmod(0o500)
    try:
        look('folder not writable').quit()
        assert not snapshots(root)
    finally:
        folder.chmod(0o700)


def own_rules(mode, root, start, port, asked, data):
    """The last rules of the user apply, also if they change before and while the lists are read for the first time."""
    def choose(app, path):
        app.ask('own-rules', 'context', 'own-rules', rules=f'||{ADS}^*{path}')

    def only(app, path):
        until(lambda: blocked(app, port, path), f'{path} never applied')
        found = [each for each in ('/one', '/two', '/three', '/four') if blocked(app, port, each)]
        assert found == [path], found
    text, = (data / 'lists/components').glob('*/list.txt')
    with held_back(text) as awaited:
        app = start()
        open_page(app, mode, root, port, lambda: choose(app, '/one'))
        until(awaited, 'nobody reads the lists')
        choose(app, '/two')
        choose(app, '/three')
    opened(app, 'first start')
    only(app, '/three')
    app.quit()
    if mode != 'encrypted':
        return
    app = start()
    open_page(app, mode, root, port)
    opened(app, 'second start')
    assert blocked(app, port, '/three'), 'the first page of the next start goes without the rules'
    app.quit()
    app = start()
    open_page(app, mode, root, port, lambda: choose(app, '/four'))
    opened(app, 'third start')
    only(app, '/four')
    app.quit()


def outcome(app, view, url, after, ends=False):
    """What became of the load: 'open' or 'blocked', or 'refused' if its context ends."""
    while True:
        app.wait('loading', view, lambda row: not row['loading'], after)
        found = {row['error']: row for row in app.events[after:]
                 if row['event'] == 'load-error' and row['name'] == view and row['url'] == url}
        if BLOCKED_BY_CLIENT in found:
            return 'blocked'
        if [row for row in app.events[after:] if row['event'] == 'loaded' and row['name'] == view
                and row['url'] == url and row['status'] == 200]:
            return 'open'
        if ABORTED in found and ends:
            return 'refused'
        # The standard mode ends the load of a listed site and starts it again with a storage of its own.
        after = 1 + next(at for at, row in enumerate(app.events) if at >= after and row['event'] == 'loading'
                         and row['name'] == view and not row['loading'])


BLOCKED_BY_CLIENT, ABORTED = -20, -3


def whole_site(app, view, host, port, asked, path):
    """Loads a page of the site, and compares what the app hears with what its server hears."""
    url, after = f'http://{host}:{port}/{path}', len(app.events)
    app.send('load', view, url=url)
    said = outcome(app, view, url, after)
    assert ((host, f'/{path}') in asked) == (said == 'open'), (said, asked)
    return said


def new_context(app, name, mode, root, strict=True):
    app.ask('context', name, 'context', mode=mode, path=str(root / f'profile-{name}'))
    if strict:
        app.ask('adblock-mode', name, 'adblock-mode', mode=AGGRESSIVE)


def new_view(app, context, name, port):
    app.send('view', name, context=context, url=f'http://{SITE}:{port}/{name}', folder='/nowhere')
    app.wait('loaded', name)


def whole_page(mode, root, start, port, asked, data):
    """A list blocks a whole site: in the strict mode from the very first page of the app on, which waits for the
    lists; in the standard mode and without blocking it opens."""
    text, = (data / 'lists/components').glob('*/list.txt')
    with held_back(text) as awaited:
        app = start()
        new_context(app, 'context', mode, root)
        url = f'http://{LISTED}:{port}/first'
        app.send('view', 'view', context='context', url=url, folder='/nowhere')
        until(awaited, 'nobody reads the lists')
        with suppress(Missing):  # Time enough for a page that does not wait.
            raise AssertionError(app.wait('loading', 'view', lambda row: not row['loading'], limit=4))
        assert not asked, asked
    assert outcome(app, 'view', url, 0) == 'blocked' and not asked, asked
    for number, (chosen, wanted) in enumerate(((STANDARD, 'open'), (AGGRESSIVE, 'blocked'), (ALLOW, 'open'),
                                               (AGGRESSIVE, 'blocked'))):
        app.ask('adblock-mode', 'context', 'adblock-mode', mode=chosen)
        said = whole_site(app, 'view', LISTED, port, asked, f'mode-{number}')
        assert said == wanted, (number, chosen, said)
        assert whole_site(app, 'view', OTHER, port, asked, f'other-{number}') == 'open'
    app.quit()


def own_whole_page(mode, root, start, port, asked, data):
    """The user's own rules, and what the user lets pass, count for the pages of their own context only."""
    app = start(disk=True)
    # The plain profile's rules are a setting of the process.
    app.ask('global-preference', 'app', 'global-preference', preference='brave.ad_block.custom_filters',
            value=f'||{PLAIN}^')
    kinds = {'plain': 'default', 'a': mode, 'b': mode}
    for name, kind in kinds.items():
        new_context(app, name, kind, root)
    if mode != 'stateless':  # It takes no rules of its own.
        app.ask('own-rules', 'a', 'own-rules', rules=f'||{OWN}^')
    for name in kinds:
        new_view(app, name, f'view-{name}', port)
    if mode != 'stateless':
        until(lambda: whole_site(app, 'view-a', OWN, port, asked, f'{time.monotonic_ns()}') == 'blocked',
              'the own rule never applied to a whole page')

    def said(path):
        return {name: tuple(whole_site(app, f'view-{name}', host, port, asked, f'{path}-{name}')
                            for host in (LISTED, OWN, PLAIN)) for name in kinds}
    own = 'open' if mode == 'stateless' else 'blocked'
    wanted = {'plain': ('blocked', 'open', 'blocked'), 'a': ('blocked', own, 'open'), 'b': ('blocked', 'open', 'open')}
    assert said('rules') == wanted, said('again')

    def go_on(name, path, always):
        assert whole_site(app, f'view-{name}', LISTED, port, asked, path) == 'blocked'
        after = len(app.events)
        app.send('script', f'view-{name}', code=f"""if ({json.dumps(always)}) document.querySelector(
            '#dont-warn-again-checkbox').click(); document.querySelector('#primary-button').click()""")
        assert outcome(app, f'view-{name}', f'http://{LISTED}:{port}/{path}', after) == 'open'
    go_on('a', 'once', always=False)
    new_view(app, 'a', 'later-a', port)
    assert [whole_site(app, view, LISTED, port, asked, f'after-once-{view}')
            for view in ('later-a', 'view-b', 'view-plain')] == ['blocked'] * 3
    go_on('plain', 'plain-always', always=True)
    until(lambda: whole_site(app, 'view-plain', LISTED, port, asked, f'{time.monotonic_ns()}') == 'open',
          'the choice for the plain profile was not kept')
    assert [whole_site(app, view, LISTED, port, asked, f'after-plain-{view}')
            for view in ('later-a', 'view-b')] == ['blocked'] * 2, 'the choice for the plain profile reached another'
    go_on('a', 'always', always=True)
    if mode != 'stateless':
        until(lambda: whole_site(app, 'later-a', LISTED, port, asked, f'{time.monotonic_ns()}') == 'open',
              'the choice for this context was not kept')
    assert whole_site(app, 'view-b', LISTED, port, asked, 'after-always') == 'blocked', 'the choice reached another'
    app.quit()


def services(mode, root, start, port, asked, data):
    """Every context reads the lists once, and nobody else does: not the process, which has no page of its own."""
    text, = (data / 'lists/components').glob('*/list.txt')
    names = ['one'] if mode in ('default', 'disk') else ['one', 'two', 'three']
    with times_opened(text) as opened:
        app = start()
        for name in names:
            new_context(app, name, mode, root)
            new_view(app, name, f'view-{name}', port)
            assert whole_site(app, f'view-{name}', LISTED, port, asked, name) == 'blocked'
        app.quit()
        assert opened() == len(names), f'{opened()} services read the lists for {len(names)} contexts'


def gone(mode, root, start, port, asked, data):
    """Contexts that are closed, locked or lose the site while a page of theirs is being checked."""
    app, chance = start(), random.Random(1)
    said = {}
    for number in range(ROUNDS):
        name, view, url = f'c{number}', f'v{number}', f'http://{LISTED}:{port}/{number}'
        path = root / ('profile' if mode == 'encrypted' else f'profile{number}')
        app.ask('context', name, 'context', mode=mode, path=str(path))
        app.ask('adblock-mode', name, 'adblock-mode', mode=AGGRESSIVE)
        after = len(app.events)
        app.send('view', view, context=name, url=url, folder='/nowhere')
        app.wait('created', view)
        time.sleep(chance.choice((0, 0, 0.005, 0.02, 0.1)))
        how = 'lock' if mode == 'encrypted' and number % 2 else 'delete' if mode == 'encrypted' else 'close'
        if how == 'delete':
            app.send('delete', name, url=url)
            app.wait('deleted', name)
            became = outcome(app, view, url, after, ends=True)
            said[became] = said.get(became, 0) + 1
        if how != 'close':
            app.ask('lock', name, 'locked')
        else:
            app.send('close', view)
        app.wait('closed', view)
        app.ask('release', name, 'released')
    assert not asked, asked
    assert set(said) <= {'blocked', 'refused'}, said
    new_context(app, 'last', mode, root)
    new_view(app, 'last', 'last-view', port)
    assert whole_site(app, 'last-view', LISTED, port, asked, 'last') == 'blocked'
    app.quit()
    return said


ROUNDS = 40
BROKEN = {
    'no list': lambda lists: next(lists.glob('components/*/list.txt')).unlink(),
    'no catalog': lambda lists: (lists / 'catalog/list_catalog.json').unlink(),
    'broken catalog': lambda lists: (lists / 'catalog/list_catalog.json').write_text('[{'),
    'empty catalog': lambda lists: (lists / 'catalog/list_catalog.json').write_text('[]'),
    'no resources': lambda lists: (lists / 'resources/resources.json').unlink(),
    'nothing': shutil.rmtree,
}


def broken_lists(mode, root, start, port, asked, data):
    """Lists that are missing or damaged block nothing, and no page waits for them forever."""
    good = root / 'good'
    shutil.copytree(data / 'lists', good)
    for name, damage in BROKEN.items():
        shutil.rmtree(data / 'lists', ignore_errors=True)
        shutil.copytree(good, data / 'lists')
        damage(data / 'lists')
        app = start()
        app.ask('context', 'context', 'context', mode=mode, path=str(root / f'profile {name}'))
        after = len(asked)
        app.send('view', 'view', context='context', url=f'http://{SITE}:{port}/first', folder='/nowhere')
        try:
            app.wait('loaded', 'view')  # Not before its frames, which a list could have blocked.
        except Missing:
            raise AssertionError(f'{name}: the page waits forever') from None
        assert [each for each in asked[after:] if each[0] == ADS], name
        app.quit()


def judge(case, mode, root, app, port, asked, restart):
    app.ask('context', 'context', 'context', mode=mode, path=str(root / 'profile'))
    lists_ready(app, port)
    here, there = (f'http://{name}:{port}' for name in (SITE, OTHER))
    everything = [*ADVERTS, 'late']
    app.send('view', 'view', context='context', url=f'{here}/first', folder='/nowhere')
    app.wait('loaded', 'view')
    result = {}

    def look(name):
        app.send('script', 'view', code='late()')
        result[name] = shown(app, 'view', everything, limit=5)
    if case == 'adverts':
        look('first page')
        visit(app, 'view', f'{here}/second')
        look('second page')
        visit(app, 'view', f'{there}/other')
        look('other site')
        assert not any(result.values()), {name: left for name, left in result.items() if left}
    elif case == 'mode':
        beside = "getComputedStyle(document.querySelector('.BesideAd')).display !== 'none'"

        def protection():
            after = len(app.events)
            app.send('protection', 'context', url=here)
            return app.wait('protection', 'context', after=after)['adblock']

        def choose(mode, name, ok=True):
            assert app.ask('adblock-mode', 'context', 'adblock-mode', check=False, mode=mode)['ok'] is ok
            visit(app, 'view', f'{here}/{name}')
        deadline = time.monotonic() + WAIT
        while not ask(app, 'view', beside):  # The site's own picture follows it.
            assert time.monotonic() < deadline, 'the standard mode is another one now'
            time.sleep(0.1)
        assert protection() == STANDARD
        choose(AGGRESSIVE, 'aggressive')
        app.send('script', 'view', code='late()')
        assert not shown(app, 'view', [*everything, 'beside']) and protection() == AGGRESSIVE
        time.sleep(4)  # Brave decides at the latest 2.5 seconds after it began to look.
        assert not shown(app, 'view', [*everything, 'beside'], limit=0)
        choose(3, 'no-mode', ok=False)
        choose(ALLOW, 'allow')
        time.sleep(4)
        assert protection() == ALLOW and shown(app, 'view', [*ADVERTS, 'beside'], limit=0) == [
            *ADVERTS, 'beside', *('inner ' + name for name in [*ADVERTS, 'beside'])]
        choose(AGGRESSIVE, 'again')
        if mode == 'encrypted':  # The profile keeps it.
            app.quit()
            app = restart()
            app.ask('context', 'context', 'context', mode=mode, path=str(root / 'profile'))
            app.send('view', 'view', context='context', url=f'{here}/first', folder='/nowhere')
            app.wait('loaded', 'view')
            assert protection() == AGGRESSIVE
        assert not shown(app, 'view', [*ADVERTS, 'beside'])
    else:
        after = len(app.events)
        target = f'http://{TARGET}:{port}/there'
        app.send('script', 'view', code=f"location.href = 'http://{WRAPPER}:{port}/?url={quote(target, safe='')}'")
        app.wait('loaded', 'view', lambda row: row['url'] == target, after)
        result['asked the wrapper'] = [each for each in asked if each[0] == WRAPPER]
        assert not result['asked the wrapper'], result
    app.quit()
    return result


# They start the app themselves.
STARTS = {'early-page': early_page, 'broken-lists': broken_lists, 'every-start': every_start,
          'changed-lists': changed_lists, 'many-lists': many_lists, 'damaged-cache': damaged_cache,
          'own-rules': own_rules, 'whole-page': whole_page, 'own-whole-page': own_whole_page, 'services': services,
          'at-the-load': at_the_load,
          'gone': gone}
# An app can switch off the copy of the lists that the engine keeps in a profile, and that a page waits for its rules.
UNCACHED = {'early-page-uncached': early_page, 'broken-lists-uncached': broken_lists,
            'every-start-uncached': partial(every_start, cached=False)}
UNSYNCED = {'at-the-load-unsynced': at_the_load}
OWN_STARTS = {**STARTS, **UNCACHED, **UNSYNCED}
CASES = ('adverts', 'mode', 'redirect', *OWN_STARTS)
# Only these contexts have compiled lists in plain files, and rules that the app can change.
ONLY = {'damaged-cache': ('disk',), 'many-lists': ('disk',), 'own-rules': ('memory', 'encrypted'),
        'own-whole-page': ('stateless', 'memory', 'encrypted'), 'gone': ('stateless', 'memory', 'encrypted')}


def run_case(context, mode, case):
    evidence = context['evidence'] / f'{case}-{mode}'
    evidence.mkdir(parents=True)
    root = Path(tempfile.mkdtemp(prefix='fp-', dir=temp_path(WORK)))
    row, app = dict(case=case, mode=mode), None
    try:
        data = data_directory(root)
        with site_server() as (port, asked):
            def start(disk=mode == 'disk'):
                nonlocal app
                switches = [f'--disable-features={name}' for name, cases in (
                    ('AdblockDATCache', UNCACHED), ('CosmeticFilterSyncLoad', UNSYNCED)) if case in cases]
                app = App(context['binary'], context['library'], root,
                          switches=[f'--alloy-data-dir={data}', *switches],
                          extra={'PROBE_PROFILE_ON_DISK': str(root / 'app/regular')} if disk else None)
                return app
            run = OWN_STARTS.get(case)
            row.update(pass_=True, detail=run(mode, root, start, port, asked, data) if run
                       else judge(case, mode, root, start(), port, asked, start))
    except Exception as error:
        errors = root / 'stderr.log'
        text = errors.read_text(errors='replace') if errors.exists() else ''
        row.update(pass_=False, error=f'{type(error).__name__}: {error}'[:900], stack=crash_stack(text),
                   trace=traceback.format_exc()[-1500:])
    finally:
        if app:
            app.close()
            (evidence / 'events.json').write_text('\n'.join(json.dumps(event) for event in app.events) + '\n')
            shutil.copy(root / 'stderr.log', evidence / 'stderr.log')
        shutil.rmtree(root, ignore_errors=True)
    (evidence / 'result.json').write_text(json.dumps(row, indent=1) + '\n')
    print('PASS' if row['pass_'] else 'FAIL', case, mode,
          '' if row['pass_'] else ' | '.join([row['error'][:400], *row['stack'][:4]]), flush=True)
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    where = parser.add_mutually_exclusive_group(required=True)
    where.add_argument('--out', type=Path, help='a build in this workspace')
    where.add_argument('--sdk', type=Path, help='an unpacked SDK; needs no Chromium build')
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--case', action='append', choices=CASES)
    parser.add_argument('--mode', action='append', choices=MODES)
    parser.add_argument('--rounds', type=int, default=ROUNDS, help='how often the case "gone" ends a context')
    args = parser.parse_args()
    globals()['ROUNDS'] = args.rounds
    evidence = args.evidence.resolve()
    assert evidence.is_relative_to(WORK) and Path(os.environ['TMPDIR']).resolve() == temp_path(WORK)
    evidence.mkdir(parents=True)
    source = SUPPORT / 'regular_download_probe.cc'
    if args.sdk:
        library = args.sdk.resolve() / 'lib'
        compile_with_sdk(source, library / 'alloy_filter_page_probe', args.sdk.resolve(), evidence)
    else:
        library = args.out.resolve()
        validate_output(WORK, library, REPO)
        compile_consumer(source, library / 'alloy_filter_page_probe', library, evidence)
    context = dict(binary=library / 'alloy_filter_page_probe', library=library, evidence=evidence)
    rows = [run_case(context, mode, case) for case in args.case or CASES for mode in args.mode or MODES
            if mode in ONLY.get(case, MODES)]
    assert rows, 'no such case in this mode'
    (evidence / 'results.json').write_text(json.dumps(rows, indent=1) + '\n')
    failed = [row for row in rows if not row['pass_']]
    print(f'{len(rows) - len(failed)} passed, {len(failed)} failed', flush=True)
    if failed:
        return 1
    print('FILTER_PAGES_PASS', flush=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
