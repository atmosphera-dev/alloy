#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""When does an app of a guest know that the advertisements of a page are hidden?

An advertisement is a magenta box with the word ADVERT. The app reads each page as
soon as it hears OnAdvertsHidden: the page itself, the pictures and the
accessibility tree. No result depends on how long something takes."""
import argparse
from collections import Counter
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import queue
import random
import shutil
import signal
import statistics
import subprocess
import tempfile
import threading
import time
import traceback

from filter_page_probe import held_back, until
from guest_test_support.display import environment
from guest_test_support.sdk_compile import compile_consumer
from guest_test_support.session import OwnedProcesses
from workspace import temp_path, validate_output, workspace_path

REPO = Path(__file__).resolve().parents[1]
WORK = workspace_path(REPO)
DATA = REPO / 'tools/testdata/alloy-data'
WAIT = 60  # Only ends a stuck case.
AGGRESSIVE, STANDARD, OFF = range(3)
RULES = '! Rules of the guest advert probe\n##.ProbeAd\n###probe-ad\n'
SITE, OTHER = 'news.localhost', 'other.localhost'
BOX = 'style="position:absolute;left:0;top:0;width:200px;height:200px;background:#f0f"'
READ = """<script>function read(root=document){return [...root.querySelectorAll('.ProbeAd,#probe-ad')].map(
e=>getComputedStyle(e).display!=='none')}</script>"""
BUSY = "<script>const c=new MessageChannel();c.port1.onmessage=()=>{const t=performance.now();" \
       "while(performance.now()<t+20);c.port2.postMessage(0)};c.port2.postMessage(0)</script>"
# The compositor draws this again and again without the page's own thread, which is busy with the first frame after
# the parsing. So pictures come that do not have what the page has changed by then. A page that is not busy before
# hides its advertisements earlier.
MOVES = '<style>@keyframes m{to{transform:translateX(200px)}}</style><div style="position:absolute;top:300px;' \
        'width:50px;height:50px;background:#080;animation:m .5s linear infinite alternate"></div>'
LATE = "<script>document.addEventListener('DOMContentLoaded',()=>requestAnimationFrame(()=>{const t=" \
       "performance.now();while(performance.now()<t+300);}))</script>"
# A frame that lets the server clear what it has stored, and tells its page what it had before and after.
CLEARS = """<script>(async()=>{const has=()=>{try{return document.cookie+localStorage.length}catch{return 0}};
document.cookie='a=1';try{localStorage.a=1}catch{}const before=has();await fetch('/clear');
parent.postMessage(before+'-'+has(),'*')})()</script>"""
CLEARING = "<script>onmessage=e=>{location.hash=e.data}</script><iframe %s src=%s/clears></iframe>"
FRAME = '<iframe style="position:absolute;left:{x}px;top:0;border:0" width=300 height=300 src="{url}"></iframe>'


def advert(attributes='class=ProbeAd'):
    return f'<div {attributes} {BOX}>ADVERT</div><p style="margin-top:250px">Words of the page</p>'


def pages(port):
    """The pages of the site. A path that begins with /hang never gets an answer."""
    other, looping = f'http://{OTHER}:{port}', "<script>setTimeout(()=>{while(1);},0)</script>"
    words = ''.join(f'<p class="word-{i % 7}-of-{i}">t</p>' for i in range(10000))
    return {
        '/small': advert(), '/id': advert('id=probe-ad'), '/busy': BUSY + advert(), '/plain': '<p>Words</p>',
        '/large': words + advert(), '/painted': advert() + '<script src=/slow?0.3></script>',
        '/painted-busy': BUSY + advert() + '<script src=/slow?0.3></script>',
        '/picture': advert() + '<img src=/hang>', '/async': '<script async src=/hang></script>' + advert(),
        '/moving': BUSY + MOVES + advert() + '<script src=/slow?0.3></script>' + LATE,
        '/style': '<link rel=stylesheet href=/hang>' + advert(),
        '/frame-hangs': advert() + '<iframe src=/hang></iframe>',
        '/script': advert() + '<script src=/hang></script>', '/defer': '<script defer src=/hang></script>' + advert(),
        '/loops-after': MOVES + advert() + "<script src=/slow?0.3></script><script>document.addEventListener("
                                           "'DOMContentLoaded',()=>requestAnimationFrame(()=>{while(1);}))</script>",
        '/endless': advert(), '/loop': advert() + '<script>while(1);</script>',
        '/inner': advert(), '/inner-loops': looping + advert(), '/inner-hangs': '<script>while(1);</script>',
        '/frame-of-site': '<p>Words</p>' + FRAME.format(x=0, url='/inner'),
        '/frame-of-other': '<p>Words</p>' + FRAME.format(x=0, url=other + '/inner'),
        '/frame-loops': advert() + FRAME.format(x=300, url=other + '/inner-loops') + '<script src=/slow?1></script>',
        '/frame-loops-first': advert() + FRAME.format(x=300, url=other + '/inner-hangs'),
        '/clears': CLEARS, '/clear': '<p>Cleared</p>',
        '/clearing-frame': CLEARING % ('', other), '/clearing-own-frame': CLEARING % ('', ''),
        '/clearing-nonce-frame': CLEARING % ('credentialless', other),
        '/hides-frame': f'<div class=ProbeAd {BOX}>ADVERT<iframe src="{other}/inner"></iframe></div>',
    }


@contextmanager
def site():
    released, asked = threading.Event(), []

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            port, path = self.server.server_port, self.path.partition('?')[0]
            asked.append(self.path)
            if path.startswith('/hang'):
                released.wait()
                return
            if path == '/slow':  # What comes before it in the page is parsed and drawn first.
                time.sleep(float(self.path.partition('?')[2]))
            kind = {'/text': 'text/plain', '/xml': 'application/xml', '/film.webm': 'video/webm'}.get(path, 'text/html')
            body = {'/film.webm': 'not a film', '/text': 'ADVERT', '/xml': '<a>ADVERT</a>', '/slow': '1'}.get(
                path) or pages(port).get(path)
            if path == '/nothing':
                self.send_response(204)
                self.end_headers()
                return
            self.send_response(200 if body else 404)
            body = body or 'none'
            if kind == 'text/html' and path != '/slow':
                body = f'<!doctype html><title>{path}</title>{READ}{body}'
            self.send_header('Content-Type', kind if path != '/slow' else 'text/javascript')
            if path in ('/clear', '/clears'):
                self.send_header('Clear-Site-Data', '"cookies", "storage"')
            if path != '/endless':
                self.send_header('Content-Length', str(len(body.encode())))
            self.end_headers()
            self.wfile.write(body.encode())
            self.wfile.flush()
            if path == '/endless':
                released.wait()
                self.close_connection = True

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
        released.set()
        server.shutdown()
        thread.join()
        server.server_close()


class Guest:
    def __init__(self, binary, out, root, data, blocking=AGGRESSIVE, mode='memory'):
        self.out, self.events, self.incoming = out, [], queue.Queue()
        self.stderr = (root / 'stderr.log').open('x')
        self.process = subprocess.Popen([binary, mode, str(data or '-'), str(blocking)], cwd=out, text=True, bufsize=1,
                                        env=environment(root / 'env', out), stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, stderr=self.stderr)
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()

    def begin(self):
        assert self.wait('active', '')['ok']
        return self

    def _read(self):
        for line in self.process.stdout:
            self.incoming.put(json.loads(line))
        self.incoming.put(None)

    def _take(self, limit):
        try:
            event = self.incoming.get(timeout=limit)
        except queue.Empty:
            return False
        assert event, f'the app ended with {self.process.wait()}'
        self.events.append(event)
        return True

    def send(self, *words):
        self.process.stdin.write(' '.join(map(str, words)) + '\n')

    def wait(self, event, view='v', matches=lambda row: True, after=0):
        end = time.monotonic() + WAIT
        while True:
            for row in self.events[after:]:
                if row['event'] == event and row['view'] == view and matches(row):
                    return row
            after = max(after, len(self.events))
            assert time.monotonic() < end and (self._take(end - time.monotonic())), \
                f'{event} of {view} never came; last {self.events[-3:]}'

    def settle(self, view='v'):
        """Whatever the guest had to say until now has arrived. |view| must answer."""
        after = len(self.events)
        self.send('read', view)
        self.wait('read', view, after=after)

    def view(self, name='v', pictures=False, tree=False):
        self.send('view', name, int(pictures), int(tree))
        self.wait('ready', name)

    def wait_any(self, names, after, view='v'):
        end = time.monotonic() + WAIT
        while not [row for row in self.events[after:] if row['event'] in names and row['view'] == view]:
            assert time.monotonic() < end and self._take(end - time.monotonic()), f'none of {names} came'

    def go(self, url, view='v'):
        """Loads |url|, and waits until the app knows that its advertisements are hidden. Returns its number."""
        after = len(self.events)
        self.send('go', view, url)
        return self.loaded(view, after), after

    def open(self, url, view='v'):
        """As go(), but does not wait for the end of the load."""
        after = len(self.events)
        self.send('go', view, url)
        self.wait('state', view, lambda row: row['url'] == url, after)
        at = next(i for i, row in enumerate(self.events) if i >= after and row.get('url') == url)
        return self.wait('hidden', view, after=at)['document'], after

    def loaded(self, view, after):
        request = self.wait('asked', view, after=after)['request']
        document = self.wait('load', view, lambda row: row['request'] == request, after)['document']
        self.wait('hidden', view, lambda row: row['document'] == document, after)
        return document

    def rows(self, event, view='v', after=0, **fields):
        return [row for row in self.events[after:] if row['event'] == event and row['view'] == view
                and all(row.get(name) == value for name, value in fields.items())]

    def quit(self):
        self.process.stdin.write('quit\n')
        self.wait('closed', '')
        self.process.stdin.close()
        assert self.process.wait(WAIT) == 0
        self.reader.join()
        for view in {row['view'] for row in self.events}:
            told = [row['document'] for row in self.rows('hidden', view)]
            assert told == sorted(set(told)) and 0 not in told, (view, told)

    def close(self):
        if self.process.poll() is None:
            self.process.kill()
            self.process.wait()
        self.stderr.close()


def hidden_in_page(guest, after):
    """What the page itself says when the app asks at the moment of the event."""
    row = guest.wait('read', matches=lambda row: row['why'] == 'hidden', after=after)
    return not any(json.loads(row['page']))


def read_at_once(start, port, _data, counts):
    """The app reads each page right after the event: in every way the advertisement is gone."""
    guest, numbers = start(), Counter()
    guest.view(pictures=True, tree=True)
    late, waited, trees = [], [], []
    for path in ['/small', '/id'] * (counts // 2) + ['/large'] + [
            '/busy', '/painted', '/painted-busy', '/moving'] * (counts // 4):
        document, before = guest.go(f'http://{SITE}:{port}{path}?{len(guest.events)}')
        at = next(i for i, row in enumerate(guest.events) if row['event'] == 'hidden' and row['document'] == document)
        assert hidden_in_page(guest, at), path
        marked = guest.wait('picture', matches=lambda row: row['document'] == document and row['marked'], after=before)
        clean = guest.wait('tree', matches=lambda row: row['document'] == document and not row['advert'], after=at)
        guest.wait('load', matches=lambda row: row['document'] == document, after=before)
        told = guest.events[at]['ms']
        stale = [row for row in guest.rows('picture', after=at, document=document) if row['advert']]
        seen = [row for row in guest.rows('picture', after=before, document=document) if row['advert']]
        numbers.update(pages=1, pages_that_showed_the_advert=bool(seen), stale_pictures=len(stale),
                       pages_with_stale_pictures=bool(stale),
                       stale_trees=len(guest.rows('tree', after=at, document=document, advert=True)))
        late += [row['ms'] - told for row in stale]
        waited.append(marked['ms'] - told)
        trees.append(clean['ms'] - told)
    wrong = [row for row in guest.rows('picture', marked=True) if row['advert']]
    assert not wrong, wrong[:3]
    guest.quit()
    return dict(numbers, last_stale_picture_ms=max(late, default=0), first_marked_picture_ms=summary(waited),
                first_clean_tree_ms=summary(trees))


def summary(values):
    return f'{statistics.median(values):.0f} ({min(values):.0f} to {max(values):.0f})'


def read_tree(start, port, _data, counts):
    """What an app has to do for a tree without the advertisements. Once a tree says that its page is loaded, it has
    none. Before that, or when the load never ends, the app calls Resync() after the event: a snapshot comes at once,
    which can be older, and then the page's own answer. In an app that is slow to take updates the answer can be in
    that snapshot already. It says so, and the app asks again."""
    guest, stale, again = start(), 0, 0
    guest.view(tree=True)
    paths = ['/small', '/busy', '/painted-busy', '/moving'] * (counts // 4) + ['/picture'] * (counts // 2)
    for number, path in enumerate(paths * 2):
        if number == len(paths):
            guest.send('nap', 'v', 200)
        document, before = guest.open(f'http://{SITE}:{port}{path}?{len(guest.events)}')
        told = next(i for i, row in enumerate(guest.events) if row['event'] == 'hidden' and row['document'] == document)
        while True:
            snapshot = guest.wait('tree', matches=lambda row: row['document'] == document and row['snapshot'],
                                  after=told)
            told = guest.events.index(snapshot) + 1
            stale += snapshot['advert']
            if not snapshot['coalesced']:
                break
            again += 1
            guest.send('resync', 'v')
        answer = guest.wait('tree', matches=lambda row: row['page'], after=told)
        assert not answer['advert'], (path, 'the answer')
        if path != '/picture':
            loaded = guest.wait('tree', matches=lambda row: row['document'] == document and row.get('loaded'),
                                after=before)
            assert not loaded['advert'], (path, 'the loaded page')
    guest.quit()
    return dict(pages=2 * len(paths), snapshots_with_advert=stale, asked_again=again)


def every_kind(start, port, data, _counts):
    """One event with the right number for each kind of document, also without lists and with blocking off."""
    base = f'http://{SITE}:{port}'
    kinds = [f'{base}/{path}' for path in ('small', 'plain', 'text', 'xml', 'missing', 'frame-of-site')] + [
        'http://127.0.0.1:9/', f'{base}/film.webm', 'data:text/html,<p>Words</p>', 'about:blank',
        'file:///etc/hostname', 'chrome://version']
    for lists, blocking in ((data, AGGRESSIVE), (data, STANDARD), (data, OFF), (None, AGGRESSIVE)):
        guest = start(lists, blocking)
        guest.view()
        for url in kinds:
            guest.go(url)
        guest.settle()
        assert len(guest.rows('hidden')) == len(guest.rows('load')) == len(kinds), Counter(
            row['event'] for row in guest.events)
        guest.quit()


def state_first(start, port, _data, _counts):
    """The app hears the address of a document before it hears that the document is hidden."""
    guest = start()
    guest.view()
    for number in range(40):
        url = f'http://{SITE}:{port}/small?{number}'
        _, after = guest.go(url)
        events = [row for row in guest.events[after:] if row['event'] == 'hidden' or row.get('url') == url]
        assert events[0]['event'] == 'state', events
    guest.quit()


def hangs(start, port, _data, _counts):
    """What hangs beside the page does not hold the event. What holds the parsing holds it, until Stop()."""
    guest = start()
    for path in ('picture', 'async', 'style', 'frame-hangs', 'frame-loops-first', 'frame-loops'):
        guest.view(path)
        after = len(guest.events)
        guest.send('go', path, f'http://{SITE}:{port}/{path}')
        document = guest.wait('hidden', path, after=after)['document']
        assert not any(json.loads(guest.wait('read', path, lambda row: row['why'] == 'hidden', after)['page'])), path
        assert path == 'frame-loops' or not guest.rows('load', path), path
        guest.send('close', path)
        guest.wait('view-closed', path)
        assert document
    # It goes on drawing without the page. The event has come, and no picture claims to be later than the hiding.
    guest.view('loops-after', pictures=True)
    guest.send('go', 'loops-after', f'http://{SITE}:{port}/loops-after')
    document = guest.wait('hidden', 'loops-after')['document']
    while len(guest.rows('picture', 'loops-after', document=document)) < 15:
        guest.wait('picture', 'loops-after', lambda row: row['document'] == document, len(guest.events))
    assert not guest.rows('picture', 'loops-after', marked=True)
    guest.send('close', 'loops-after')
    for path in ('script', 'defer', 'endless'):
        guest.view(path)
        after = len(guest.events)
        guest.send('go', path, f'http://{SITE}:{port}/{path}')
        guest.wait('state', path, lambda row: row['url'].endswith(path), after)
        read_until(guest, path)  # What has come can be read. The rest never comes.
        assert not guest.rows('hidden', path), path
        guest.send('control', path, 'stop')
        document = guest.wait('hidden', path, after=after)['document']
        assert guest.wait('load', path, after=after)['document'] == document
        after = len(guest.events)
        guest.send('read', path)
        assert guest.wait('read', path, after=after)['page'] == '[false]', path
    guest.quit()


def read_until(guest, view):
    """Asks the page until its box is there."""
    def there():
        after = len(guest.events)
        guest.send('read', view)
        return guest.wait('read', view, after=after)['page'] not in ('null', '[]')
    until(there, f'the box of {view} never came')


def leaves(start, port, _data, _counts):
    """A document that is left gets no event any more; what follows it gets its own."""
    guest = start()
    guest.view(pictures=True)
    base = f'http://{SITE}:{port}'
    for number, path in enumerate(('small', 'large', 'script', 'busy') * 3):
        after = len(guest.events)
        guest.send('go', 'v', f'{base}/{path}?left-{number}')
        guest.wait('state', matches=lambda row: row['url'].endswith(f'left-{number}'), after=after)
        document, _ = guest.go(f'{base}/small?{number}')
        assert len(guest.rows('hidden', document=document)) == 1
    first, _ = guest.go(f'{base}/small')
    second, _ = guest.go(f'{base}/plain')
    for action in ('back', 'forward', 'reload', 'back'):
        after = len(guest.events)
        guest.send('control', 'v', action)
        now = guest.loaded('v', after)
        guest.wait('picture', matches=lambda row: row['document'] == now and row['marked'], after=after)
        assert now > second > first, (action, now, second)
        second = now
    # A request without a page leaves the old one there, under the new number.
    now, after = guest.go(f'{base}/nothing')
    assert now > second, (now, second)
    assert hidden_in_page(guest, after)
    guest.quit()


def killed_frame(start, port, _data, _counts):
    """The process of a frame goes away while the page is loading: the page still gets its event."""
    guest, chance = start(), random.Random(1)
    guest.view()

    def renderers():
        owned = OwnedProcesses(guest.process.pid, guest.out)
        return owned, {row['pid']: fd for row, fd in zip(owned.members, owned.handles) if row['role'] == 'renderer'}
    ends = Counter()
    for number in range(12):
        guest.go(f'http://{SITE}:{port}/plain?{number}')
        owned, before = renderers()
        owned.close()
        after, new = len(guest.events), []
        guest.send('go', 'v', f'http://{SITE}:{port}/frame-loops?{number}')
        time.sleep(chance.choice((0.1, 0.4, 0.8)))
        end = time.monotonic() + WAIT
        while not new:
            assert guest.process.poll() is None and time.monotonic() < end, 'no renderer for the frame'
            owned, now = renderers()
            new = [fd for pid, fd in now.items() if pid not in before]
            for fd in new:
                signal.pidfd_send_signal(fd, signal.SIGKILL)
            killed = time.monotonic() * 1000  # The clock of the app's events.
            owned.close()
        guest.wait_any(('hidden', 'gone'), after)
        end = next(row for row in guest.events[after:] if row['event'] in ('hidden', 'gone'))
        ends[end['event'] if end['ms'] > killed else 'too early to count'] += 1
    assert ends['hidden'] >= 6, ends
    guest.quit()
    return dict(ends)


def frames(start, port, _data, _counts):
    """Frames that were parsed before the page are hidden with it, also those of another site."""
    guest = start()
    guest.view(pictures=True)
    for number, path in enumerate(('frame-of-site', 'frame-of-other', 'hides-frame', 'frame-loops') * 5):
        after = len(guest.events)
        guest.send('go', 'v', f'http://{SITE}:{port}/{path}?{number}')
        document = guest.wait('hidden', after=after)['document']
        # A frame that is parsed later hides its box itself, soon after.
        guest.wait('picture', matches=lambda row: row['document'] == document and not row['advert'], after=after)
        if path in ('hides-frame', 'frame-of-site'):
            guest.wait('picture', matches=lambda row: row['document'] == document and row['marked'], after=after)
    guest.quit()


def late_lists(start, port, data, _counts):
    """The lists are held back. The page waits for them, and so does the event."""
    text, = (data / 'lists/components').glob('*/list.txt')
    with held_back(text) as awaited:
        guest = start()
        guest.view()
        guest.send('go', 'v', f'http://{SITE}:{port}/small')
        def read():
            assert guest.process.poll() is None, 'the app ended'
            return awaited()
        until(read, 'nobody reads the lists')
        time.sleep(2)  # Time enough for an event that does not wait.
        guest.send('view', 'other', 0, 0)
        guest.wait('ready', 'other')
        assert not guest.rows('hidden')
    guest.wait('hidden')
    assert hidden_in_page(guest, 0)
    guest.quit()


def popup(start, port, _data, _counts):
    """A popup and its page, too. A popup begins with an empty document."""
    guest = start()
    guest.view(pictures=True)
    guest.go(f'http://{SITE}:{port}/plain')
    guest.send('open', 'v', '/small')
    guest.wait('state', 'popup', lambda row: row['url'].endswith('/small'))
    document = guest.wait('load', 'popup', lambda row: row['status'] == 200)['document']
    guest.wait('hidden', 'popup', lambda row: row['document'] == document)
    guest.quit()


def many(start, port, _data, counts):
    """As many events as documents, none twice, however fast they follow each other."""
    guest = start()
    guest.view()
    for number in range(counts * 25):
        guest.go(f'http://{SITE}:{port}/small?{number}')
    assert len(guest.rows('hidden')) == counts * 25
    first = len(guest.events)
    for number in range(counts * 5):  # Nobody waits here, so most of them never begin.
        guest.send('go', 'v', f'http://{SITE}:{port}/small?fast-{number}')
    guest.wait('asked', matches=lambda row: row['request'] == counts * 30)
    guest.wait('load', matches=lambda row: row['status'] == 200, after=first)
    guest.go(f'http://{SITE}:{port}/small?last')
    guest.quit()
    return dict(events=len(guest.rows('hidden')), loaded=len(guest.rows('load', status=200)))


def clears_site_data(start, port, _data, _counts):
    """A server may clear the data of its site, also in a frame with storage of its own: Chromium 158 took the
    partition of such a frame for a mistake and ended the whole session. What a frame of another site had before and
    after is only noted."""
    guest = start()
    guest.view()
    told = {}
    for path in ('/clearing-own-frame', '/clearing-frame', '/clearing-nonce-frame'):
        url = f'http://{SITE}:{port}{path}'
        _, after = guest.go(url)
        told[path] = guest.wait('state', matches=lambda row: '#' in row['url'], after=after)['url'].partition('#')[2]
    guest.settle()
    guest.quit()
    assert told['/clearing-own-frame'] == 'a=11-0', told
    return told


CASES = {'clears-site-data': clears_site_data,
         'read-at-once': read_at_once, 'read-tree': read_tree, 'every-kind': every_kind,
         'state-first': state_first, 'hangs': hangs, 'leaves': leaves, 'killed-frame': killed_frame,
         'frames': frames, 'late-lists': late_lists, 'popup': popup, 'many': many}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--case', action='append', choices=CASES)
    parser.add_argument('--pages', type=int, default=40, help='how many pages some cases load')
    args = parser.parse_args(argv)
    if args.pages < 4:
        parser.error('fewer than 4 pages would leave out some kinds')
    out = args.out.resolve()
    validate_output(WORK, out, REPO)
    evidence = args.evidence.absolute()
    evidence.mkdir(parents=True)
    binary, results = out / 'alloy_guest_adverts_probe', []
    compile_consumer(REPO / 'tools/guest_test_support/adverts_probe.cc', binary, out, evidence)
    for name in args.case or CASES:
        root, guests = Path(tempfile.mkdtemp(prefix='adverts-', dir=temp_path(WORK))), []
        data = root / 'data'
        shutil.copytree(DATA, data)
        next(data.glob('lists/components/*/list.txt')).write_text(RULES)

        def start(lists=data, blocking=AGGRESSIVE):
            place = root / f'guest-{len(guests)}'
            place.mkdir()
            guests.append(Guest(binary, out, place, lists, blocking))
            return guests[-1].begin()
        row = dict(case=name)
        try:
            with site() as (port, _):
                row['detail'] = CASES[name](start, port, data, args.pages)
            row['passed'] = True
        except Exception as error:  # Every case runs, and each says what is wrong.
            row.update(passed=False, error=f'{type(error).__name__}: {str(error)[:1500]}', trace=traceback.format_exc())
        finally:
            for guest in guests:
                guest.close()
        for number, guest in enumerate(guests):
            (evidence / f'{name}-{number}.json').write_text(json.dumps(guest.events))
        shutil.rmtree(root, ignore_errors=True)
        results.append(row)
        print('PASS' if row['passed'] else 'FAIL', name, row.get('error') or row.get('detail') or '', flush=True)
        (evidence / 'results.json').write_text(json.dumps(results, indent=2) + '\n')
    binary.unlink()
    failed = sum(not row['passed'] for row in results)
    print(f'{len(results) - failed} passed, {failed} failed')
    if failed:
        raise SystemExit(1)
    print('GUEST_ADVERTS_PASS')


if __name__ == '__main__':
    main()
