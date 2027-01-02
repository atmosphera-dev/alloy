#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""In-process DevTools of regular off-screen views, without a debugging port.

Every case runs in its own app process, once per storage mode. The app sends
with CefBrowserHost::SendDevToolsMessage; whatever a case learns about a page
came back through CefDevToolsMessageObserver::OnDevToolsMessage."""
import argparse
import base64
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import traceback
from types import SimpleNamespace
from urllib.parse import urlsplit
import uuid
import zlib

from guest_devtools_probe import Channel
from guest_test_support.native_consumer import native_consumer_executable
from guest_test_support.sdk_compile import compile_consumer, compile_with_sdk
from regular_download_probe import App, crash_stack
from workspace import temp_path, validate_output, validate_workspace, workspace_path

REPO = Path(__file__).resolve().parents[1]
WORK = workspace_path(REPO)
SUPPORT = REPO / 'tools/guest_test_support'
MODES = ('stateless', 'memory', 'encrypted')
WORLD = 'alloy inspector'
BINDING = 'reportToApp'
ZOOM = 1.2  # The page scale of CEF's zoom level 1.
PIXEL = 1 / 64  # Chromium's layout unit, so the smallest difference it can place.

PAGE = '''<!doctype html><html lang="en"><head><meta charset="utf-8"><title>inspected</title>
<style>
body { margin: 0; height: 4000px; font: 16px/20px monospace }
.box { position: absolute; box-sizing: content-box }
#target { left: 40px; top: 60px; width: 200px; height: 100px; background-color: rgb(10, 20, 30);
  margin: 5px 11px 13px 17px; border: 3px solid rgb(0, 0, 0); padding: 7px 9px }
#cover { left: 180px; top: 90px; width: 40px; height: 30px; background-color: rgb(200, 0, 0) }
#turned { left: 400px; top: 100px; width: 90px; height: 50px; transform: rotate(30deg) }
#fraction { left: 300.25px; top: 250.5px; width: 33.75px; height: 21.5px }
#low { left: 70px; top: 1500px; width: 160px; height: 80px; border: 2px solid rgb(0, 0, 0) }
#low-cover { left: 100px; top: 1520px; width: 20px; height: 20px }
#open { left: 40px; top: 300px }
</style></head><body>
<!-- a remark --><main id="main" class="a b"><p id="first">one <b>two</b> three</p><p></p></main>
<div class="box" id="target" data-kind="probe"></div><div class="box" id="cover"></div>
<div class="box" id="turned"></div><div class="box" id="fraction"></div>
<div class="box" id="low"></div><div class="box" id="low-cover"></div>
<div class="box" id="open"><span>light text</span></div><div id="closed"></div>
<script>
const sawAtStart = [typeof __BINDING__, typeof privateValue];
const roots = new Map();
for (const [id, mode] of [['open', 'open'], ['closed', 'closed']]) {
  const host = document.getElementById(id), root = host.attachShadow({mode});
  root.innerHTML = `<section id="in-${id}" style="width: 120px; height: 40px"><i>${mode} root</i></section>`;
  roots.set(host, root);
}
// The page's own account of its tree; tree_shape() gives DevTools' in the same form.
function shape(node) {
  if (node.nodeType === Node.TEXT_NODE || node.nodeType === Node.COMMENT_NODE)
    return [node.nodeName, node.data];
  return [node.localName || node.nodeName, [...node.attributes || []].map(a => [a.name, a.value]),
          roots.has(node) ? [shape(roots.get(node))] : [],
          [...node.childNodes].filter(n => n.nodeType !== Node.TEXT_NODE || n.data.trim()).map(shape)];
}
const element = id => document.getElementById(id);
const rect = id => { const r = element(id).getBoundingClientRect(); return [r.left, r.top, r.right, r.bottom]; };
// Settles in the frame in which the condition holds, however long that takes.
const when = condition => new Promise(done => {
  const look = () => condition() ? done(true) : requestAnimationFrame(look);
  look();
});
if (location.search === '?ticking') setInterval(() => console.log('tick ' + location.host), 5);
</script></body></html>'''.replace('__BINDING__', BINDING)


@contextmanager
def site_server(answers=None):
    """Pages at /page and, for any path in `answers`, that body."""
    class Handler(BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def do_GET(self):
            path = urlsplit(self.path).path
            body, kind = (PAGE, 'text/html') if path == '/page' else ((answers or {}).get(path), 'text/plain')
            if body is None:
                self.send_error(404)
                return
            self.send_response(200)
            self.send_header('Content-Type', kind)
            self.send_header('Content-Length', str(len(body.encode())))
            self.end_headers()
            self.wfile.write(body.encode())

        def do_POST(self):
            self.rfile.read(int(self.headers['Content-Length']))
            self.do_GET()

        def log_message(self, *_args):
            pass

    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    server.daemon_threads = True
    thread = threading.Thread(target=server.serve_forever)
    thread.start()
    try:
        yield server.server_port
    finally:
        server.shutdown()
        thread.join()
        server.server_close()


class Inspector(Channel):
    """One regular view's DevTools session. The commands are those of the guest probe."""

    def __init__(self, app, view):
        super().__init__(SimpleNamespace(client=app), view)
        self.app, self.view = app, view

    def send(self, method, **params):
        number, self.next_id = self.next_id, self.next_id + 1
        self.app.send('cdp', self.view, message=json.dumps(dict(id=number, method=method, params=params)))
        return number

    def reply(self, method, **params):
        after = len(self.app.events)
        number = self.send(method, **params)
        return self.wait(lambda message: message.get('id') == number, after)

    def wait(self, predicate, after=0):
        return json.loads(self.app.wait(
            'cdp', self.view, lambda row: predicate(json.loads(row['message'])), after)['message'])

    def enable(self, *domains):
        for domain in domains:
            self.call(domain + '.enable')

    def document(self):
        return self.call('DOM.getDocument', depth=-1, pierce=True)['root']

    def node(self, selector):
        root = self.call('DOM.getDocument')['root']['nodeId']
        number = self.call('DOM.querySelector', nodeId=root, selector=selector)['nodeId']
        assert number, f'no node for {selector}'
        return number


class Case:
    def __init__(self, context, mode, name):
        self.context, self.mode, self.name = context, mode, name
        self.evidence = context['evidence'] / f'{name}-{mode}'
        self.evidence.mkdir(parents=True)
        # Chromium's sockets need short paths, so the case works outside the evidence.
        self.root = Path(tempfile.mkdtemp(prefix='rt-', dir=temp_path(WORK)))
        # Unique, so that whatever a scan finds came from this case.
        self.secret = uuid.uuid4().hex
        self.site, self.other = (f'{name}{self.secret}.localhost' for name in ('inspected', 'other'))
        self.answers = {}

    def start(self, switches=()):
        self.app = App(self.context['binary'], self.context['library'], self.root, switches=switches)
        return self.app

    def url(self, site=None, query='', path='/page'):
        return f'http://{site or self.site}:{self.port}{path}{query}'

    def open_context(self, name='context', mode=None):
        self.app.ask('context', name, 'context', mode=mode or self.mode, path=str(self.root / 'profile'))

    def view(self, name='view', context='context', site=None, query=''):
        url = self.url(site, query)
        self.app.send('view', name, context=context, url=url)
        self.loaded(name, url)
        return Inspector(self.app, name)

    def loaded(self, name, url, after=0):
        row = self.app.wait('loaded', name, after=after)
        assert (row['status'], row['url']) == (200, url), row

    def load(self, view, url):
        after = len(self.app.events)
        self.app.send('load', view, url=url)
        self.loaded(view, url, after)

    def finish(self):
        """A case only counts if its app also ends well, now or when the case ended it."""
        if not self.app.seen('shutdown', 'app'):
            self.app.quit()

    def begin(self):
        self.start()
        self.open_context()
        return self.view()


# Case 1
def tree_shape(node):
    """A DevTools node as the page's own shape() describes it."""
    if node['nodeType'] in (3, 8):  # Text and comments.
        return [node['nodeName'], node['nodeValue']]
    names = node.get('attributes', [])
    return [node['localName'] or node['nodeName'], [list(pair) for pair in zip(names[::2], names[1::2])],
            [tree_shape(root) for root in node.get('shadowRoots', [])],
            [tree_shape(child) for child in node.get('children', [])]]


def node_with_id(node, name):
    """The node id of the element with this id attribute in a DevTools tree."""
    names = node.get('attributes', [])
    if dict(zip(names[::2], names[1::2])).get('id') == name:
        return node['nodeId']
    return next(filter(None, (node_with_id(child, name) for child in node.get('children', []))), None)


def tree(case):
    page = case.begin()
    seen, own = tree_shape(page.document()), page.evaluate('shape(document)')
    assert seen == own, dict(devtools=seen, page=own)
    # The page's account must itself hold what the comparison is about.
    for text in ('open root', 'closed root', 'light text', ' a remark ', 'two', 'inspected'):
        assert json.dumps(text) in json.dumps(seen), f'{text!r} is not in the tree'


def execute_method(case):
    """CefBrowserHost::ExecuteDevToolsMethod speaks to the same session as SendDevToolsMessage."""
    page = case.begin()

    def execute(method, **params):
        number, page.next_id = page.next_id, page.next_id + 1
        after = len(case.app.events)
        case.app.ask('execute', page.view, 'executed', id=number, method=method, params=params)
        return page.wait(lambda message: message.get('id') == number, after)
    refused = page.reply('DOM.undo')
    assert 'not enabled' in refused['error']['message'], refused
    assert 'result' in execute('DOM.enable')
    page.call('DOM.undo')  # Sent the other way, and the domain is on.
    root = execute('DOM.getDocument', depth=-1, pierce=True)['result']['root']
    assert tree_shape(root) == page.evaluate('shape(document)')
    assert not session_of(case.app.events, page.view)['ended']


# Cases 2 and 3 look at the page as it opens, scrolled, zoomed, and both.
def positions(page):
    """Each position of the page with its scroll offset, once the page has reached it."""
    for zoomed in (False, True):
        if zoomed:
            page.app.send('zoom', page.view, level=1.0)
            assert page.evaluate(f'when(() => Math.abs(devicePixelRatio - {ZOOM}) < 0.001)', awaitPromise=True)
        for scroll in (0, 1300):
            page.evaluate(f'scrollTo(0, {scroll})')
            # A zoomed page scrolls by whole device pixels.
            assert abs(page.evaluate('scrollY') - scroll) < 1, page.evaluate('scrollY')
            yield dict(zoomed=zoomed, scroll=scroll)


def element_at_point(case):
    page = case.begin()
    page.enable('DOM')
    page.document()
    # In CSS pixels of the document, which is what DevTools expects, not of the window.
    points = {0: {(60, 80): 'target', (200, 100): 'cover', (445, 125): 'turned', (50, 320): 'in-open'},
              1300: {(80, 1510): 'low', (110, 1530): 'low-cover'}}
    found = []
    for position in positions(page):
        for (x, y), expected in points[position['scroll']].items():
            hit = page.call('DOM.getNodeForLocation', x=x, y=y)
            node = page.call('DOM.describeNode', nodeId=hit['nodeId'])['node']
            names = node['attributes']
            name = dict(zip(names[::2], names[1::2])).get('id')
            assert node['backendNodeId'] == hit['backendNodeId'] and name == expected, (position, x, y, name)
            found.append([position, x, y, name])
    return dict(found=found)


def bounds(quad):
    """The upright rectangle around the four corners of a DevTools quad."""
    return [min(quad[::2]), min(quad[1::2]), max(quad[::2]), max(quad[1::2])]


def close_to(first, second, limit=PIXEL):
    return len(first) == len(second) and all(abs(a - b) <= limit for a, b in zip(first, second))


def box(case):
    page = case.begin()
    page.enable('DOM')
    measured = []
    for position in positions(page):
        for name in ('target', 'cover', 'turned', 'fraction', 'low'):
            model = page.call('DOM.getBoxModel', nodeId=page.node('#' + name))['model']
            rect = page.evaluate(f"rect('{name}')")
            assert close_to(bounds(model['border']), rect), (position, name, model['border'], rect)
            assert [model['width'], model['height']] == \
                page.evaluate(f"[element('{name}').offsetWidth, element('{name}').offsetHeight]"), (name, model)
            measured.append([position, name, rect])
        left, top, right, bottom = page.evaluate("rect('target')")
        model = page.call('DOM.getBoxModel', nodeId=page.node('#target'))['model']
        for part, inset in dict(margin=(-17, -5, -11, -13), padding=(3, 3, 3, 3), content=(12, 10, 12, 10)).items():
            expected = [left + inset[0], top + inset[1], right - inset[2], bottom - inset[3]]
            assert close_to(bounds(model[part]), expected, 1 / ZOOM if position['zoomed'] else PIXEL), \
                (position, part, model[part], expected)
    return dict(measured=measured)


# Case 4
def png_pixel(data, x, y):
    """The colour of one pixel of an 8-bit RGB or RGBA PNG without interlacing."""
    assert data.startswith(b'\x89PNG\r\n\x1a\n'), data[:16]
    offset, packed, header = 8, b'', None
    while offset < len(data):
        length, = struct.unpack_from('>I', data, offset)
        kind, body = data[offset + 4:offset + 8], data[offset + 8:offset + 8 + length]
        if kind == b'IHDR':
            header = struct.unpack('>IIBBBBB', body)
        elif kind == b'IDAT':
            packed += body
        offset += 12 + length
    width, height, depth, color, _, _, interlaced = header
    assert depth == 8 and color in (2, 6) and not interlaced and x < width and y < height, (header, x, y)
    size = 3 if color == 2 else 4
    raw, stride = zlib.decompress(packed), width * size
    above = bytearray(stride)
    for row in range(y + 1):
        start = row * (stride + 1)
        method, line = raw[start], bytearray(raw[start + 1:start + 1 + stride])
        for index in range(stride):
            left = line[index - size] if index >= size else 0
            up, corner = above[index], above[index - size] if index >= size else 0
            nearest = min((left, up, corner), key=lambda value: abs(left + up - corner - value))
            line[index] = (line[index] + (0, left, up, (left + up) // 2, nearest)[method]) & 255
        above = line
    return list(above[x * size:x * size + 3])


def style_edit(case):
    page = case.begin()
    page.enable('DOM', 'CSS', 'Page')
    node = page.node('#target')

    def look():
        """The page's own computed style, and the pixel in the middle of the element."""
        style = page.evaluate("(s => [s.backgroundColor, s.width])(getComputedStyle(element('target')))")
        picture = base64.b64decode(page.call('Page.captureScreenshot', format='png')['data'])
        return style, png_pixel(picture, 100, 100)
    before = (['rgb(10, 20, 30)', '200px'], [10, 20, 30])
    assert look() == before, look()
    rules = page.call('CSS.getMatchedStylesForNode', nodeId=node)['matchedCSSRules']
    style, = [row['rule']['style'] for row in rules if row['rule']['selectorList']['text'] == '#target']
    text = style['cssText'].replace('rgb(10, 20, 30)', 'rgb(40, 150, 60)').replace('200px', '260px')
    page.call('DOM.markUndoableState')
    edited = page.call('CSS.setStyleTexts', edits=[dict(
        styleSheetId=style['styleSheetId'], range=style['range'], text=text)])['styles']
    assert [row['cssText'] for row in edited] == [text], edited
    after = look()
    assert after == (['rgb(40, 150, 60)', '260px'], [40, 150, 60]), after
    page.call('DOM.undo')
    undone = look()
    assert undone == before, undone
    return dict(edited=after, undone=undone)


# Case 5
def private_world(case):
    page = case.begin()
    page.enable('Page', 'Runtime')
    page.call('Runtime.addBinding', name=BINDING, executionContextName=WORLD)
    page.call('Page.addScriptToEvaluateOnNewDocument', worldName=WORLD, source=f'''
        globalThis.privateValue = 'private';
        addEventListener('DOMContentLoaded', () =>
          {BINDING}(JSON.stringify([location.href, privateValue, document.title, typeof shape])));''')
    reports = []
    # A document of the same site, one of another site, and back again.
    for site, query in ((case.site, '?second'), (case.other, '?third'), (case.site, '?fourth')):
        url = case.url(site, query)
        after = len(case.app.events)
        case.load(page.view, url)
        report = page.event('Runtime.bindingCalled',
                            lambda p: p['name'] == BINDING and json.loads(p['payload'])[0] == url, after)
        # The private world reads the document but not the page's own functions.
        assert json.loads(report['payload']) == [url, 'private', 'inspected', 'undefined'], report
        world = report['executionContextId']
        created = page.event('Runtime.executionContextCreated',
                             lambda p: p['context']['id'] == world and p['context']['name'] == WORLD, after)
        assert not created['context']['auxData']['isDefault'], created
        inside = f'[typeof {BINDING}, typeof privateValue]'
        assert page.evaluate(inside, contextId=world) == ['function', 'string']
        # Neither while the page's first script ran, nor now.
        assert page.evaluate(f'[sawAtStart, {inside}]') == [['undefined'] * 2] * 2, page.evaluate('sawAtStart')
        reports.append(report['payload'])
    return dict(reports=reports)


# Case 6
def tree_events(case):
    page = case.begin()
    page.enable('DOM')
    # Events name the nodes of the last tree asked for; asking again would start over.
    main = node_with_id(page.document(), 'main')

    def change(code, method, matches):
        after = len(case.app.events)
        case.app.send('script', page.view, code=code)  # The page changes itself.
        return page.event(method, matches, after)
    # In this document, in the next one of the same site, and in one of another site.
    for following in (case.url(query='?second'), case.url(case.other, '?third'), None):
        assert main, 'the tree has no #main'
        added = change("element('main').append(Object.assign(document.createElement('u'), {id: 'added'}))",
                       'DOM.childNodeInserted', lambda p: p['parentNodeId'] == main)['node']
        assert added['localName'] == 'u' and added['attributes'] == ['id', 'added'], added
        changed = change("element('added').setAttribute('data-state', 'new')", 'DOM.attributeModified',
                         lambda p: p['nodeId'] == added['nodeId'])
        assert (changed['name'], changed['value']) == ('data-state', 'new'), changed
        change("element('added').remove()", 'DOM.childNodeRemoved',
               lambda p: (p['parentNodeId'], p['nodeId']) == (main, added['nodeId']))
        if not following:
            break
        after = len(case.app.events)
        case.load(page.view, following)
        page.event('DOM.documentUpdated', after=after)
        root = page.document()
        assert tree_shape(root) == page.evaluate('shape(document)')
        main = node_with_id(root, 'main')


# Case 7
def session_of(events, view):
    """A view's DevTools callbacks: one attachment, at most one end, and nothing after it."""
    kinds = [row['event'] for row in events
             if row['name'] == view and row['event'] in ('attached', 'cdp', 'detached')]
    assert kinds[:1] == ['attached'] and kinds.count('attached') == 1, (view, kinds[:5])
    assert 'detached' not in kinds[:-1], (view, 'messages after the end', kinds[kinds.index('detached'):][:5])
    return dict(messages=kinds.count('cdp'), ended=kinds[-1] == 'detached')


def navigation(case):
    page = case.begin()
    page.enable('Runtime', 'Network', 'DOM', 'Page')
    for site in (case.other, case.site):
        url = case.url(site, '?ticking')
        after = len(case.app.events)
        case.load(page.view, url)
        # Nothing is enabled again, and every domain goes on for the new document.
        page.event('Network.requestWillBeSent', lambda p: p['request']['url'] == url, after)
        page.event('Runtime.consoleAPICalled',
                   lambda p: p['args'][0]['value'] == f'tick {site}:{case.port}', after)
        page.event('Page.loadEventFired', after=after)
        page.event('DOM.documentUpdated', after=after)
        assert page.evaluate('location.href') == url
    session = session_of(case.app.events, page.view)
    assert not session['ended'], session
    case.app.quit()
    assert session_of(case.app.events, page.view)['ended']


def ending(end):
    def run(case):
        """Ends a busy session with a command in flight, while another view's session goes on."""
        app = case.start()
        case.open_context()
        # A lock ends every view of its context, so the other view has its own.
        elsewhere = 'context' if end is not lock else 'elsewhere'
        if end is lock:
            case.open_context(elsewhere, 'memory')
        page = case.view(query='?ticking')
        other = case.view('other', elsewhere, case.other)
        page.enable('Runtime', 'Network', 'DOM')
        page.event('Runtime.consoleAPICalled')
        other.enable('DOM')
        pending = page.send('Runtime.evaluate', expression='new Promise(() => {})', awaitPromise=True)
        page.call('DOM.getDocument')  # The unanswered command has arrived.
        end(case)
        app.wait('detached', page.view)
        app.wait('closed', page.view)
        for _ in range(3):
            assert other.evaluate('document.title') == 'inspected'
            assert tree_shape(other.document()) == other.evaluate('shape(document)')
        assert not session_of(app.events, other.view)['ended'], 'the other view lost its session'
        app.quit()
        session = session_of(app.events, page.view)
        assert session['ended'], session
        assert not [row for row in app.events if row['event'] == 'cdp' and row['name'] == page.view and
                    json.loads(row['message']).get('id') == pending], 'the unanswerable command was answered'
        assert session_of(app.events, other.view)['ended']
        return session
    return run


def close(case):
    case.app.send('close', 'view')


def lock(case):
    case.app.ask('lock', 'context', 'locked')


def delete_record(case):
    case.app.ask('delete', 'context', 'deleted', url=case.url(path='/'))


# Case 8
LISTENERS = r'''
import json, os, pathlib, sys
found = {}
for pid in sys.argv[1:]:
    process = pathlib.Path('/proc') / pid
    try:
        listening = set()
        for name in ('tcp', 'tcp6'):
            for line in (process / 'net' / name).read_text().splitlines()[1:]:
                fields = line.split()
                if fields[3] == '0A':
                    listening.add('socket:[' + fields[9] + ']')
        held = []
        for descriptor in (process / 'fd').iterdir():
            try:
                held.append(os.readlink(descriptor))
            except FileNotFoundError:
                pass
        found[pid] = sorted(listening.intersection(held))
    except (FileNotFoundError, ProcessLookupError):
        pass
print(json.dumps(found))
'''


def process_tree(root):
    """The process and all its living descendants."""
    children = {}
    for path in Path('/proc').glob('[0-9]*/stat'):
        try:
            state, parent = path.read_text().rsplit(')', 1)[1].split()[:2]
        except (FileNotFoundError, ProcessLookupError):
            continue
        if state != 'Z':
            children.setdefault(int(parent), []).append(int(path.parent.name))
    tree = [root]
    for pid in tree:
        tree += children.get(pid, [])
    return tree


def listeners(pids, prefix=('sudo', '-n')):
    """The listening TCP sockets each process holds. Chromium's sandbox needs root to look."""
    return json.loads(subprocess.run([*prefix, sys.executable, '-c', LISTENERS, *map(str, pids)],
                                     capture_output=True, text=True, check=True).stdout)


def listeners_of_tree(root, look=listeners):
    """The listening sockets of a process tree in which nothing started or ended meanwhile,
    and every one that an earlier look has found, even if its process has ended since."""
    seen = {}
    for _ in range(100):
        pids = set(process_tree(root))
        held = look(pids)
        for pid, sockets in held.items():
            if sockets:
                seen[pid] = sorted({*seen.get(pid, []), *sockets})
        if set(map(int, held)) == pids == set(process_tree(root)):
            return held | seen
    raise AssertionError('the processes never stood still, so some were not looked at')


def no_port(case):
    page = case.begin()
    page.enable('Runtime', 'Network', 'DOM', 'CSS', 'Page')
    assert page.evaluate('document.title') == 'inspected'
    held = listeners_of_tree(case.app.process.pid)
    # The browser, its zygotes, the network service and the page's renderer.
    assert len(held) > 4 and not any(held.values()), held
    files = [str(path.relative_to(case.root)) for path in case.root.rglob('DevToolsActivePort')]
    assert not files, files
    return dict(processes=len(held))


# Case 9
def belongs_to(path, owner):
    try:
        return path.lstat().st_uid == owner
    except FileNotFoundError:  # Deleted while looking.
        return False


def traces(roots, words, owner):
    """Files of this user under the roots whose name or content holds one of the words."""
    needles = [word.encode(code) for word in words for code in ('utf-8', 'utf-16-le')]
    found, looked = [], 0
    for root in roots:
        for folder, folders, names in os.walk(root, onerror=refuse):
            here = Path(folder)
            folders[:] = [name for name in folders if belongs_to(here / name, owner)]
            for path in [here / name for name in folders + names]:
                if not belongs_to(path, owner):
                    continue
                try:
                    content = path.read_bytes() if path.is_file() and not path.is_symlink() else b''
                except FileNotFoundError:
                    continue
                looked += 1
                if any(needle in content or needle in os.fsencode(path) for needle in needles):
                    found.append(str(path))
    return found, looked


def refuse(error):
    if not isinstance(error, FileNotFoundError):
        raise error


def no_record(case):
    words = {name: f'{name}{case.secret}' for name in ('path', 'query', 'post', 'body')}
    path = '/' + words['path']
    case.answers[path] = words['body'] * 1000
    page = case.begin()
    page.enable('Runtime', 'Page')
    page.call('Network.enable', maxTotalBufferSize=1 << 24, maxResourceBufferSize=1 << 23, maxPostDataSize=1 << 20)
    after = len(case.app.events)
    page.evaluate(f"fetch('{path}?{words['query']}', {{method: 'POST', body: '{words['post']}'}}).then(r => r.text())",
                  awaitPromise=True)
    sent = page.event('Network.requestWillBeSent', lambda p: path in p['request']['url'], after)
    page.event('Network.loadingFinished', lambda p: p['requestId'] == sent['requestId'], after)
    # The app got all of it, so there was something to leave behind.
    assert sent['request']['url'] == case.url(path=path, query='?' + words['query']), sent
    assert page.call('Network.getRequestPostData', requestId=sent['requestId'])['postData'] == words['post']
    body = page.call('Network.getResponseBody', requestId=sent['requestId'])
    assert body['body'] == case.answers[path], len(body['body'])
    document = case.url(case.other, '?' + words['query'])
    after = len(case.app.events)
    case.load(page.view, document)
    sent = page.event('Network.requestWillBeSent', lambda p: p['request']['url'] == document, after)
    page.event('Network.loadingFinished', lambda p: p['requestId'] == sent['requestId'], after)
    assert page.call('Network.getResponseBody', requestId=sent['requestId'])['body'] == PAGE

    # Every word ends in the case's secret, and so do both sites.
    roots = [case.root, Path('/tmp'), Path('/var/tmp'), Path('/dev/shm')]
    running, looked = traces(roots, [case.secret], os.getuid())
    if case.mode == 'encrypted':
        case.app.ask('lock', 'context', 'locked')
    case.app.quit()
    ended, _ = traces(roots, [case.secret], os.getuid())
    assert not running and not ended, dict(running=running, ended=ended)
    return dict(files=looked)


CASES = {  # Name: the check and the modes in which its situation exists.
    'tree': (tree, MODES),
    'execute-method': (execute_method, MODES),
    'element-at-point': (element_at_point, MODES),
    'box': (box, MODES),
    'style-edit': (style_edit, MODES),
    'private-world': (private_world, MODES),
    'tree-events': (tree_events, MODES),
    'navigation': (navigation, MODES),
    'close': (ending(close), MODES),
    'lock': (ending(lock), ('encrypted',)),
    'record-deletion': (ending(delete_record), ('encrypted',)),
    'no-port': (no_port, MODES),
    'no-record': (no_record, MODES),
}


def run_case(context, mode, name):
    """One of the context's cases in an app process of its own."""
    case = Case(context, mode, name)
    case.app = None
    row = dict(case=name, mode=mode)
    try:
        with site_server(case.answers) as case.port:
            detail = context['cases'][name][0](case)
            case.finish()
        row.update(pass_=True, detail=detail)
    except Exception as error:
        if case.app:
            case.app.close()
        errors = case.root / 'stderr.log'
        text = errors.read_text(errors='replace') if errors.exists() else ''
        row.update(pass_=False, error=f'{type(error).__name__}: {error}'[:2000], stack=crash_stack(text),
                   trace=traceback.format_exc()[-3000:])
    finally:
        if case.app:
            case.app.close()
            (case.evidence / 'events.json').write_text(
                '\n'.join(json.dumps(event) for event in case.app.events) + '\n')
        if (case.root / 'stderr.log').exists():
            shutil.copy(case.root / 'stderr.log', case.evidence / 'stderr.log')
        shutil.rmtree(case.root, ignore_errors=True)
    (case.evidence / 'result.json').write_text(json.dumps(row, indent=1) + '\n')
    print(('PASS' if row['pass_'] else 'FAIL'), name, mode,
          '' if row['pass_'] else ' | '.join([row['error'][:300], *row['stack'][:4]]), flush=True)
    return row


def main(cases=CASES, marker='REGULAR_DEVTOOLS_PASS', description=__doc__):
    parser = argparse.ArgumentParser(description=description)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument('--out', type=Path, help='the build of the selected workspace')
    source.add_argument('--sdk', type=Path, help='an unpacked SDK archive, without any build')
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--case', action='append', choices=cases)
    parser.add_argument('--mode', action='append', choices=MODES)
    parser.add_argument('--jobs', type=int, default=4)
    args = parser.parse_args()
    evidence = args.evidence.resolve()
    if args.out:
        validate_output(WORK, args.out.resolve(), REPO)
    else:
        validate_workspace(WORK, REPO)
    assert evidence.is_relative_to(WORK) and Path(os.environ['TMPDIR']).resolve() == temp_path(WORK)
    evidence.mkdir(parents=True)
    library = args.out.resolve() if args.out else args.sdk.resolve() / 'lib'
    pairs = [(mode, name) for name in args.case or cases for mode in args.mode or MODES if mode in cases[name][1]]
    # Its own executable, so that another run can't replace it halfway.
    with native_consumer_executable(library) as binary, ThreadPoolExecutor(args.jobs) as pool:
        if args.out:
            compile_consumer(SUPPORT / 'regular_devtools_probe.cc', binary, library, evidence)
        else:
            compile_with_sdk(SUPPORT / 'regular_devtools_probe.cc', binary, args.sdk.resolve(), evidence)
        context = dict(binary=binary, library=library, evidence=evidence, cases=cases)
        rows = list(pool.map(lambda pair: run_case(context, *pair), pairs))
    (evidence / 'results.json').write_text(json.dumps(rows, indent=1) + '\n')
    failed = [row for row in rows if not row['pass_']]
    print(f'{len(rows) - len(failed)} passed, {len(failed)} failed', flush=True)
    if failed or not rows:
        return 1
    print(marker, flush=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
