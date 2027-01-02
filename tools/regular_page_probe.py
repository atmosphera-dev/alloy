#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Pages of regular off-screen views: find in page.

It uses the app and the runner of regular_devtools_probe.py."""
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import threading
from urllib.parse import urlsplit

import regular_devtools_probe as regular

WORD = 'needle'
PLAIN = '<!doctype html><title>plain</title><p>plain</p>'


class PageServer:
    """One site that can go away and come back at the same address."""

    def __init__(self, pages=None):
        self.pages = {'/': (200, PLAIN), **(pages or {})}
        self.port, self.server = 0, None
        self.asked = []

    def start(self):
        outer = self

        class Handler(BaseHTTPRequestHandler):
            # HTTP/1.0, so no open connection outlives the server.
            def do_GET(self):
                path = urlsplit(self.path).path
                outer.asked.append(path)
                status, body = outer.pages.get(path, (200, PLAIN))
                self.send_response(status)
                self.send_header('Content-Type', 'text/html')
                self.send_header('Content-Length', str(len(body)))
                self.send_header('Cache-Control', 'no-store')
                self.end_headers()
                self.wfile.write(body.encode())

            def log_message(self, *_args):
                pass

        self.server = ThreadingHTTPServer(('127.0.0.1', self.port), Handler)
        self.server.daemon_threads = True
        self.port = self.server.server_port
        self.thread = threading.Thread(target=self.server.serve_forever)
        self.thread.start()
        return self

    def stop(self):
        if self.server:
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


def open_view(case, name, url):
    """A view on any address. The caller waits for what it expects of the page."""
    case.app.send('view', name, context='context', url=url)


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
        server.pages['/find'] = (200, find_page(case.url(case.other, path='/frame')))
        server.pages['/frame'] = (200, FIND_FRAME)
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


CASES = {  # Name: the check and the modes in which its situation exists.
    'find': (find, regular.MODES),
}


if __name__ == '__main__':
    raise SystemExit(regular.main(CASES, 'REGULAR_PAGES_PASS', __doc__))
