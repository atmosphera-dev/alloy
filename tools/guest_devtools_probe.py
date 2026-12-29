#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Drive the private guest DevTools channel through the public SDK."""
import argparse
import base64
from contextlib import contextmanager
import http.server
import json
import os
from pathlib import Path
import struct
import threading
import time
from urllib.parse import urlsplit
import zlib

from guest_lock_probe import (
    Members, abort_account, assert_no_runtime_entries, disposable_account,
    inventory_equal, protected, root_inventory, run, scratch_of, snapshot,
)
from guest_test_support.session import RENDERER_CRASH_ABORT, Client
from workspace import validate_output, workspace_path

REPO = Path(__file__).resolve().parents[1]
WORK = workspace_path(REPO)
DENIED_HOST = 'denied.localhost'
CHUNK = 512 * 1024
METHOD_REFUSED = -32601
PAGE = '''<!doctype html><title>READY</title>
<style>#probe { color: rgb(1, 2, 3); width: 40px }</style>
<body><div id="probe" onclick="clicks++">text</div><input type="file">
<canvas id="noise" width="1200" height="900"></canvas><script>
let clicks = 0, ticks = 0;
// Incompressible pixels make the screenshot larger than one wire part.
const canvas = document.querySelector('canvas'), context = canvas.getContext('2d');
const image = context.createImageData(canvas.width, canvas.height);
for (let i = 0; i < image.data.length; i += 65536)
  crypto.getRandomValues(image.data.subarray(i, i + 65536));
for (let i = 3; i < image.data.length; i += 4) image.data[i] = 255;
context.putImageData(image, 0, 0);
setInterval(() => console.log('tick', ++ticks), 20);
const attempt = url => fetch(url, {mode: 'no-cors', cache: 'no-store'})
  .then(response => response.arrayBuffer()).then(() => 'loaded', () => 'blocked');
</script>'''


@contextmanager
def fixture_server():
    requests = []
    closing = threading.Event()

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            path = urlsplit(self.path).path
            requests.append((self.headers.get('Host', '').rsplit(':', 1)[0], path))
            if path == '/held':  # Never answered, so the page keeps loading.
                closing.wait()
                return
            body, kind = {'/page': (PAGE, 'text/html; charset=utf-8')}.get(
                path, ('body of ' + path, 'text/plain'))
            body = body.encode()
            self.send_response(200)
            self.send_header('Content-Type', kind)
            self.send_header('Cache-Control', 'no-store')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *_args):
            pass

    with http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            yield server.server_port, requests
        finally:
            closing.set()
            server.shutdown()
            thread.join()


def wait_until(condition, what):
    deadline = time.monotonic() + 60
    while not condition():
        assert time.monotonic() < deadline, what
        time.sleep(0.02)


def png_size(data):
    """Decode a whole PNG and return its size, checking every pixel row exists."""
    assert data.startswith(b'\x89PNG\r\n\x1a\n'), data[:16]
    offset, pixels, header = 8, b'', None
    while offset < len(data):
        length, = struct.unpack_from('>I', data, offset)
        kind, body = data[offset + 4:offset + 8], data[offset + 8:offset + 8 + length]
        checksum, = struct.unpack_from('>I', data, offset + 8 + length)
        assert zlib.crc32(kind + body) == checksum, kind
        if kind == b'IHDR':
            header = struct.unpack('>IIBBBBB', body)
        elif kind == b'IDAT':
            pixels += body
        offset += 12 + length
    width, height, depth, color, *_ = header
    channels = {2: 3, 6: 4}[color]
    assert len(zlib.decompress(pixels)) == height * (1 + width * channels * depth // 8), header
    return width, height


def error_of(reply, method):
    """The clear refusal the guest's method gate must send."""
    error = reply.get('error', {})
    assert error.get('code') == METHOD_REFUSED and error.get('message'), (method, reply)
    return error['message']


def channel_history(events, channel):
    """One channel's callbacks in order; its close must be single and last."""
    kinds = [row['event'] for row in events
             if row['event'] in ('cdp', 'cdp-unavailable', 'cdp-closed') and row['channel'] == channel]
    assert kinds.count('cdp-closed') == 1 and kinds[-1] == 'cdp-closed', (channel, kinds[-5:])
    return kinds


class Guest:
    """The consumer's session commands."""

    def __init__(self, client):
        self.client = client

    def command(self, op, **fields):
        after = len(self.client.events)
        self.client.send(json.dumps(dict(fields, op=op)))
        queued = self.client.wait('guest', 'queued', lambda row: row['op'] == op, after=after)
        assert queued['ok'], queued
        return after

    def create(self):
        after = self.command('create')
        return self.client.wait('guest', 'view-ready', after=after)['view']

    def navigate(self, view, url):
        after = self.command('navigate', view=view, url=url)
        loaded = self.client.wait('guest', 'load', lambda row: row['view'] == view and row['request'], after=after)
        assert loaded['status'] == 200, loaded

    def back(self, view):
        after = self.command('back', view=view)
        return self.client.wait('guest', 'load', lambda row: row['view'] == view and row['request'], after=after)

    def attach(self, view, restart=False):
        after = self.command('cdp-start', view=view, restart=restart)
        started = self.client.wait('guest', 'cdp-started', after=after)
        assert started['ok'], started
        return Channel(self, started['channel'])


class Channel:
    """One attachment, spoken to in CDP."""

    def __init__(self, guest, number):
        self.guest, self.number, self.next_id = guest, number, 1

    def send(self, method, session=None, **params):
        message = dict(id=self.next_id, method=method, params=params)
        if session is not None:
            message['sessionId'] = session
        self.next_id += 1
        self.guest.command('cdp-send', channel=self.number, message=json.dumps(message))
        return message['id']

    def wait(self, predicate, after=0):
        found = []

        def matches(row):
            if row['channel'] != self.number:
                return False
            message = json.loads(row['message'])
            if predicate(message):
                found.append(message)
                return True
            return False
        self.guest.client.wait('guest', 'cdp', matches, after=after)
        return found[0]

    def reply(self, method, session=None, **params):
        after = len(self.guest.client.events)
        number = self.send(method, session, **params)
        return self.wait(lambda message: message.get('id') == number, after)

    def call(self, method, **params):
        reply = self.reply(method, **params)
        assert 'result' in reply, (method, reply)
        return reply['result']

    def event(self, method, predicate=lambda params: True, after=0):
        return self.wait(lambda message: message.get('method') == method and
                         predicate(message.get('params', {})), after)['params']

    def evaluate(self, expression, **options):
        result = self.call('Runtime.evaluate', expression=expression, returnByValue=True, **options)
        assert 'exceptionDetails' not in result, (expression, result)
        return result['result'].get('value')

    def closed(self):
        self.guest.client.wait('guest', 'cdp-closed', lambda row: row['channel'] == self.number)


def runtime(channel):
    after = len(channel.guest.client.events)
    channel.call('Runtime.enable')
    assert channel.evaluate('6 * 7') == 42
    logged = channel.event('Runtime.consoleAPICalled', lambda p: p['args'][0]['value'] == 'tick', after)
    channel.evaluate("setTimeout(() => { throw new Error('PROBE') }, 0)")
    thrown = channel.event('Runtime.exceptionThrown', after=after)
    assert 'PROBE' in thrown['exceptionDetails']['exception']['description'], thrown
    return dict(console=logged['type'], exception=thrown['exceptionDetails']['text'])


def inspection(channel):
    for domain in ('DOM', 'CSS', 'Page'):
        channel.call(domain + '.enable')
    root = channel.call('DOM.getDocument')['root']['nodeId']
    node = channel.call('DOM.querySelector', nodeId=root, selector='#probe')['nodeId']
    assert node and 'text' in channel.call('DOM.getOuterHTML', nodeId=node)['outerHTML']
    style = {row['name']: row['value'] for row in
             channel.call('CSS.getComputedStyleForNode', nodeId=node)['computedStyle']}
    assert style['color'] == 'rgb(1, 2, 3)' and style['width'] == '40px', style
    encoded = channel.call('Page.captureScreenshot', format='png')['data']
    assert len(encoded) > CHUNK, ('screenshot fits one part', len(encoded))
    width, height = png_size(base64.b64decode(encoded))
    assert width >= 640 and height >= 480, (width, height)
    return dict(node=node, screenshot=[width, height], encoded=len(encoded))


def network(channel, base):
    channel.call('Network.enable')
    after = len(channel.guest.client.events)
    assert channel.evaluate(f"attempt('{base}/data')", awaitPromise=True) == 'loaded'
    sent = channel.event('Network.requestWillBeSent', lambda p: p['request']['url'].endswith('/data'), after)
    number = sent['requestId']
    received = channel.event('Network.responseReceived', lambda p: p['requestId'] == number, after)
    channel.event('Network.loadingFinished', lambda p: p['requestId'] == number, after)
    body = channel.call('Network.getResponseBody', requestId=number)
    assert received['response']['status'] == 200 and body['body'] == 'body of /data', (received, body)
    return dict(request=number, status=200, body=body['body'])


def streamed_body(channel, base):
    """IO.read works without local file access: the stream lives in memory."""
    channel.call('Fetch.enable', patterns=[dict(urlPattern='*/stream', requestStage='Response')])
    after = len(channel.guest.client.events)
    channel.evaluate(f"window.outcome = attempt('{base}/stream'); 0")
    request = channel.event('Fetch.requestPaused', after=after)['requestId']
    handle = channel.call('Fetch.takeResponseBodyAsStream', requestId=request)['stream']
    body, done = b'', False
    while not done:
        part = channel.call('IO.read', handle=handle)
        data = part['data']
        body += base64.b64decode(data) if part.get('base64Encoded') else data.encode()
        done = part['eof']
    channel.call('IO.close', handle=handle)
    channel.call('Fetch.failRequest', requestId=request, errorReason='Aborted')
    assert channel.evaluate('window.outcome', awaitPromise=True) == 'blocked'
    channel.call('Fetch.disable')
    assert body == b'body of /stream', body
    return dict(body=body.decode())


def durable_body(channel, view, port):
    """Have Chromium keep a body outside its page, and prove that it did."""
    base = f'http://127.0.0.1:{port}'
    channel.call('Network.disable')
    channel.call('Network.enable', maxTotalBufferSize=1 << 20, enableDurableMessages=True)
    after = len(channel.guest.client.events)
    assert channel.evaluate(f"attempt('{base}/durable')", awaitPromise=True) == 'loaded'
    number = channel.event('Network.requestWillBeSent',
                           lambda p: p['request']['url'].endswith('/durable'), after)['requestId']
    channel.event('Network.loadingFinished', lambda p: p['requestId'] == number, after)
    # The renderer that loaded it is gone after this; a plain body would be too.
    channel.guest.navigate(view, f'http://localhost:{port}/page')
    body = channel.call('Network.getResponseBody', requestId=number)['body']
    assert body == 'body of /durable', body
    channel.guest.navigate(view, base + '/page')
    return number


def back_while_attached(channel, view, port):
    """The channel follows the app's own Back, with its domains still enabled."""
    guest = channel.guest
    guest.navigate(view, f'http://127.0.0.1:{port}/page?first')
    guest.navigate(view, f'http://localhost:{port}/page?second')
    assert channel.evaluate('location.host + location.search') == f'localhost:{port}?second'
    completed = guest.back(view)
    # Zero when the page came back from memory without an HTTP response.
    assert completed['status'] in (0, 200) and completed['document'], completed
    assert channel.evaluate('location.host + location.search') == f'127.0.0.1:{port}?first'
    after = len(guest.client.events)
    channel.event('Runtime.consoleAPICalled', after=after)
    return dict(status=completed['status'])


def navigation_and_crash(channel, view, port):
    guest = channel.guest
    guest.navigate(view, f'http://localhost:{port}/page')
    assert channel.evaluate('location.hostname') == 'localhost'
    # Domains enabled before the cross-site renderer swap are still enabled.
    after = len(guest.client.events)
    channel.event('Runtime.consoleAPICalled', after=after)
    after = len(guest.client.events)
    with Members(guest.client.process.pid) as members:
        killed = members.kill('renderer')
    channel.event('Inspector.targetCrashed', after=after)
    guest.navigate(view, f'http://127.0.0.1:{port}/page')
    assert channel.evaluate('location.hostname') == '127.0.0.1'
    return dict(renderers_killed=len(killed))


def other_country(channel, view, port):
    """A page sees the time zone and the forms of dates and numbers the app chose."""
    guest = channel.guest
    seen = """(day => [day.getHours(), Intl.DateTimeFormat().resolvedOptions().timeZone,
        Intl.DateTimeFormat().resolvedOptions().locale, (1234.5).toLocaleString(),
        day.toLocaleDateString()])(new Date(Date.UTC(2026, 0, 31, 20)))"""
    abroad = [5, 'Asia/Tokyo', 'de-DE', '1.234,5', '1.2.2026']
    own = channel.evaluate(seen)
    assert own[1:3] != abroad[1:3], own
    reply = channel.reply('Emulation.setTimezoneOverride', timezoneId='Nowhere/Land')
    assert 'error' in reply and channel.evaluate(seen) == own, reply
    channel.call('Emulation.setTimezoneOverride', timezoneId='Asia/Tokyo')
    channel.call('Emulation.setLocaleOverride', locale='de-DE')
    assert channel.evaluate(seen) == abroad, channel.evaluate(seen)
    # It stays with the view: another site means another renderer.
    guest.navigate(view, f'http://localhost:{port}/page')
    assert channel.evaluate(seen) == abroad, channel.evaluate(seen)
    # A view without the choice keeps its own country on another site.
    other = guest.create()
    guest.navigate(other, f'http://127.0.0.1:{port}/page')
    beside = guest.attach(other)
    assert beside.evaluate(seen) == own, beside.evaluate(seen)
    guest.command('close-view', view=other)
    beside.closed()
    channel.call('Emulation.setTimezoneOverride', timezoneId='')
    channel.call('Emulation.setLocaleOverride')
    assert channel.evaluate(seen) == own, channel.evaluate(seen)
    guest.navigate(view, f'http://127.0.0.1:{port}/page')
    assert channel.evaluate(seen) == own, channel.evaluate(seen)
    return dict(own=own, abroad=abroad)


def renderer_gone(channel, view, base, requests):
    """The app hears once of each lost page, idle or not, before any completion."""
    guest, client = channel.guest, channel.guest.client

    def lose_page(after):
        with Members(client.process.pid) as members:
            members.kill('renderer')
        gone = client.wait('guest', 'renderer-gone', lambda row: row['view'] == view, after=after)
        return gone['document']

    def reload():
        after = guest.command('reload', view=view)
        loaded = client.wait('guest', 'load', lambda row: row['view'] == view and row['request'], after=after)
        assert loaded['status'] == 200, loaded
        return loaded['document']

    def seen(after):
        return [(row['event'], row.get('document')) for row in client.events[after:]
                if row['event'] in ('renderer-gone', 'load') and row['view'] == view]
    guest.navigate(view, base + '/page')
    first = reload()
    after = len(client.events)
    assert lose_page(after) == first
    second = reload()
    assert seen(after) == [('renderer-gone', first), ('load', second)], seen(after)

    after = guest.command('navigate', view=view, url=base + '/held')
    wait_until(lambda: any(path == '/held' for _, path in requests), 'the page is loading')
    assert lose_page(after) == second
    ended = client.wait('guest', 'load', lambda row: row['view'] == view and row['request'], after=after)
    assert ended['status'] == RENDERER_CRASH_ABORT, ended
    assert [event for event, _ in seen(after)] == ['renderer-gone', 'load'], seen(after)
    return dict(lost=[first, second], again=reload())


def refusals(channel, view, base, requests):
    client = channel.guest.client
    before = len(client.events)
    root = channel.call('DOM.getDocument')['root']['nodeId']
    field = channel.call('DOM.querySelector', nodeId=root, selector='input')['nodeId']
    frame = channel.call('Page.getFrameTree')['frameTree']['frame']['id']
    box = channel.evaluate("(r => [r.x + 5, r.y + 5])(document.querySelector('#probe').getBoundingClientRect())")
    click = dict(x=box[0], y=box[1], button='left', clickCount=1)
    cases = (
        ('Input.dispatchMouseEvent', dict(click, type='mousePressed')),
        ('Input.dispatchMouseEvent', dict(click, type='mouseReleased')),
        ('DOM.setFileInputFiles', dict(files=['/etc/hostname'], nodeId=field)),
        ('Page.setDownloadBehavior', dict(behavior='allow', downloadPath='/tmp')),
        ('Tracing.start', {}),
        ('Target.createTarget', dict(url=base + '/created')),
        ('Browser.close', {}),
        ('Network.loadNetworkResource', dict(frameId=frame, url=base + '/resource', options=dict(
            disableCache=True, includeCredentials=False))),
    )
    rows = [dict(method=method, message=error_of(channel.reply(method, **params), method))
            for method, params in cases]
    rows.append(dict(method='sessionId', message=error_of(
        channel.reply('Runtime.evaluate', session='child', expression='document.title = "ESCAPED"'),
        'sessionId')))
    assert channel.evaluate('[clicks, document.querySelector("input").files.length, document.title]') == \
        [0, 0, 'READY']
    assert not {'/created', '/resource'} & {path for _, path in requests}, requests
    assert not [row for row in client.events[before:]
                if row['event'] in ('view-ready', 'view-closed', 'closed')], client.events[before:]
    return rows


def guarded(channel, view, port, requests):
    guest = channel.guest
    denied = f'http://{DENIED_HOST}:{port}'

    def reached(path):
        return (DENIED_HOST, path) in requests
    # The same route works until the app denies the host.
    assert channel.evaluate(f"attempt('{denied}/control')", awaitPromise=True) == 'loaded'
    assert reached('/control'), requests
    after = guest.command('deny-host', host=DENIED_HOST)
    assert guest.client.wait('guest', 'policy', after=after)['ok']
    assert channel.evaluate(f"attempt('{denied}/script')", awaitPromise=True) == 'blocked'
    navigated = channel.call('Page.navigate', url=denied + '/navigate')
    assert navigated.get('errorText'), navigated
    guest.navigate(view, f'http://127.0.0.1:{port}/page')
    channel.call('Fetch.enable', patterns=[dict(urlPattern='*/rewrite*')])
    after = len(guest.client.events)
    channel.evaluate(f"window.outcome = attempt('http://127.0.0.1:{port}/rewrite'); 0")
    paused = channel.event('Fetch.requestPaused', after=after)
    channel.call('Fetch.continueRequest', requestId=paused['requestId'], url=denied + '/fetch')
    assert channel.evaluate('window.outcome', awaitPromise=True) == 'blocked'
    channel.call('Fetch.disable')
    leaked = [path for host, path in requests if host == DENIED_HOST and path != '/control']
    assert not leaked, leaked
    return dict(navigate=navigated['errorText'])


def restart(channel, old_requests):
    client = channel.guest.client
    assert channel.evaluate('ticks') > 0
    after = channel.guest.command('cdp-stop', channel=channel.number)
    channel.closed()
    # The consumer starts the next endpoint from inside OnClosed.
    started = client.wait('guest', 'cdp-started', after=after)
    assert started['ok'], started
    fresh = Channel(channel.guest, started['channel'])
    after = len(client.events)
    ticks = fresh.evaluate('ticks')
    grown = fresh.evaluate(f'new Promise(done => setInterval(() => ticks > {ticks} + 5 && done(ticks), 5))',
                           awaitPromise=True)
    assert grown > ticks, (ticks, grown)
    # The page kept logging; nothing the old session enabled is still on.
    events = [json.loads(row['message']).get('method') for row in client.events[after:]
              if row['event'] == 'cdp']
    assert events and not any(events), events
    fresh.call('Network.enable')
    lost = {}
    for kind, request in old_requests.items():
        reply = fresh.reply('Network.getResponseBody', requestId=request)
        assert 'error' in reply, (kind, reply)
        lost[kind] = reply['error']['message']
    assert 'cdp-unavailable' not in channel_history(client.events, channel.number)
    return fresh, dict(old_bodies=lost)


SYSTEM_STATE = r'''
import json, os, pathlib, stat, sys
scratch = int(sys.argv[1]); listeners = []; writable = []
for pid in sys.argv[2:]:
    p = pathlib.Path('/proc') / pid
    try:
        inodes = set()
        for name in ('tcp', 'tcp6'):
            for line in (p / 'net' / name).read_text().splitlines()[1:]:
                fields = line.split()
                if fields[3] == '0A': inodes.add((name, fields[9]))
        for line in (p / 'net/unix').read_text().splitlines()[1:]:
            fields = line.split()
            if int(fields[3], 16) & 0x10000: inodes.add(('unix', fields[6]))
        for fd in (p / 'fd').iterdir():
            try:
                target = os.readlink(fd); info = fd.stat()
                flags = next(int(l.split()[1], 8) for l in
                             (p / 'fdinfo' / fd.name).read_text().splitlines() if l.startswith('flags:'))
            except FileNotFoundError: continue
            for kind, inode in inodes:
                if target == f'socket:[{inode}]': listeners.append([pid, kind, inode])
            if (stat.S_ISREG(info.st_mode) and flags & os.O_ACCMODE != os.O_RDONLY and
                    info.st_dev != scratch and not target.startswith(('/memfd:', '/proc/'))):
                writable.append([pid, target])
    except (FileNotFoundError, ProcessLookupError): pass
print(json.dumps(dict(listeners=listeners, writable=writable)))
'''


def system_state(client):
    """Listening sockets and disk-backed writable files of every guest process."""
    rows = snapshot(client.process.pid)
    owner, descriptor, _ = scratch_of(rows)
    device = run(['sudo', '-n', 'stat', '-L', '-c', '%d', f'/proc/{owner}/fd/{descriptor}'],
                 capture_output=True).stdout.strip()
    pids = [str(row['pid']) for row in rows]
    state = json.loads(run(['sudo', '-n', 'python3', '-c', SYSTEM_STATE, device, *pids],
                           capture_output=True).stdout)
    assert len(pids) > 4, rows
    return dict(state, processes=len(pids))


def assert_private(state):
    assert not state['listeners'] and not state['writable'], state


def attach_before_first_page(guest, base):
    """Commands sent to a still blank view run once its first page loads."""
    view = guest.create()
    channel = guest.attach(view)
    after = len(guest.client.events)
    enabled = channel.send('Network.enable')
    guest.navigate(view, base + '/page')
    channel.wait(lambda message: message.get('id') == enabled and 'result' in message, after)
    channel.event('Network.requestWillBeSent', lambda p: p['request']['url'] == base + '/page', after)
    assert channel.evaluate('document.title') == 'READY'
    return channel


def close_while_pending(guest, view, channel, last):
    pending = 'new Promise(() => {})'
    channel.send('Runtime.evaluate', expression=pending, awaitPromise=True)
    guest.command('close-view', view=view)
    channel.closed()
    guest.client.wait('guest', 'view-closed', lambda row: row['view'] == view)
    last.send('Runtime.evaluate', expression=pending, awaitPromise=True)
    guest.command('close')
    guest.client.closed()


def activate(client, **settings):
    guest = Guest(client)
    guest.command('start', required='data-writes-denied', **settings)
    prepared = client.wait('guest', 'prepared')
    protected(prepared)
    assert prepared['devtools'] and prepared['capability'], prepared
    client.active()
    return guest


def lost_connection(client, port):
    """The guest's browser process dies: unavailable, then closed, both once."""
    guest = activate(client)
    view = guest.create()
    guest.navigate(view, f'http://127.0.0.1:{port}/page')
    channel = guest.attach(view)
    assert channel.evaluate('document.title') == 'READY'
    with Members(client.process.pid) as members:
        members.kill('browser')
        client.closed(reason='failed')
        members.exited()
    client.finish()
    kinds = channel_history(client.events, channel.number)
    assert kinds.count('cdp-unavailable') == 1 and kinds[-2] == 'cdp-unavailable', kinds[-5:]
    return dict(callbacks=kinds[-2:])


def exercise(client, port, requests, unchanged):
    results = {}
    guest = activate(client)
    view = guest.create()
    base = f'http://127.0.0.1:{port}'
    guest.navigate(view, base + '/page')
    before = system_state(client)
    channel = guest.attach(view, restart=True)
    results['runtime'] = runtime(channel)
    results['inspection'] = inspection(channel)
    results['network'] = network(channel, base)
    results['streamed_body'] = streamed_body(channel, base)
    results['other_country'] = other_country(channel, view, port)
    results['navigation_and_crash'] = navigation_and_crash(channel, view, port)
    results['renderer_gone'] = renderer_gone(channel, view, base, requests)
    results['back_while_attached'] = back_while_attached(channel, view, port)
    guest.navigate(view, base + '/page')
    results['refusals'] = refusals(channel, view, base, requests)
    results['guarded'] = guarded(channel, view, port, requests)
    old = dict(durable=durable_body(channel, view, port))
    old['plain'] = network(channel, base)['request']
    attached = system_state(client)
    assert_private(attached)
    unchanged()
    results['private'] = dict(before=before, attached=attached)
    fresh, results['restart'] = restart(channel, old)
    last = attach_before_first_page(guest, base)
    results['attach_before_first_page'] = dict(channel=last.number)
    close_while_pending(guest, view, fresh, last)
    client.finish()
    for number in (channel.number, fresh.number, last.number):
        assert 'cdp-unavailable' not in channel_history(client.events, number)
    results['close_while_pending'] = dict(channels=last.number)
    # One loss in navigation_and_crash, two in renderer_gone, none by closing.
    assert sum(row['event'] == 'renderer-gone' for row in client.events) == 3
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--evidence', type=Path, required=True)
    args = parser.parse_args()
    out = args.out.resolve()
    validate_output(WORK, out, REPO)
    evidence = args.evidence.resolve()
    assert evidence.is_relative_to(WORK), 'Use the assigned disk-backed guest workspace'
    evidence.mkdir(parents=True, exist_ok=False)
    with fixture_server() as (port, requests), disposable_account(evidence) as (name, home):
        roots = [home, Path('/tmp'), Path('/var/tmp')]
        baseline = root_inventory(roots)

        def unchanged():
            inventory_equal(baseline, root_inventory(roots))
        prefix = ['sudo', '-n', '-u', name, 'env', '-i', 'PATH=/usr/bin:/bin', 'LANG=C.UTF-8',
                  'HOME=' + str(home), 'LD_LIBRARY_PATH=' + str(out)]

        def launch(directory):
            return Client(out, evidence / directory, launch_prefix=prefix, launch_environment=os.environ,
                          abort_callback=lambda process: abort_account(name, process),
                          command=[str(out / 'alloy_guest_devtools_consumer')])
        with launch('client') as client:
            results = exercise(client, port, requests, unchanged)
        with launch('lost') as client:
            results['lost_connection'] = lost_connection(client, port)
        assert_no_runtime_entries(out)
        unchanged()
        results['unchanged_paths'] = len(baseline)
    (evidence / 'result.json').write_text(json.dumps(results, indent=2) + '\n')
    for case in results:
        print('CASE', case, 'passed')
    print('GUEST_DEVTOOLS_PASS', flush=True)


if __name__ == '__main__':
    main()
