#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Prove that a guest without a certificate handler refuses untrusted
certificates and offers no way around.

Nothing here trusts the fixture's certificate, and no switch ignores certificate
errors. The guest gets no certificate database.
"""
import argparse
import base64
from contextlib import closing, contextmanager
import hashlib
import http.server
import json
import os
from pathlib import Path
import socket
import sqlite3
import ssl
import subprocess
import threading
from urllib.parse import urlsplit

from guest_devtools_probe import activate
from guest_lock_probe import (
    abort_account, assert_no_runtime_entries, disposable_account, inventory_equal, root_inventory,
    run, scratch_of, snapshot,
)
from guest_test_support.session import Client
from workspace import validate_output, workspace_path

REPO = Path(__file__).resolve().parents[1]
WORK = workspace_path(REPO)
AUTHORITY_INVALID = -202
# The whole top-level domain is in Chromium's HSTS preload list.
HSTS_HOST = 'alloy-certificate-fixture.dev'
PAGE = '''<!doctype html><title>READY</title><link rel="icon" href="data:,"><script>
const image = url => new Promise(done => {
  const element = new Image();
  element.onload = () => done('loaded'); element.onerror = () => done('blocked');
  element.src = url;
});
const load = url => fetch(url, {mode: 'no-cors', cache: 'no-store'})
  .then(response => response.arrayBuffer()).then(() => 'loaded', () => 'blocked');
const websocket = url => new Promise(done => {
  const connection = new WebSocket(url);
  connection.onopen = () => done('loaded'); connection.onerror = () => done('blocked');
});
// The framed page reports itself, an error page cannot.
const frame = url => new Promise(done => {
  const element = document.createElement('iframe');
  const heard = event => event.source === element.contentWindow && finish('loaded');
  const finish = result => { removeEventListener('message', heard); done(result); };
  addEventListener('message', heard);
  element.onload = () => load('/barrier').then(() => finish('blocked'));
  element.src = url; document.body.append(element);
});
const dedicated = url => new Promise(done => {
  const worker = new Worker('/worker.js');
  worker.onmessage = event => done(event.data); worker.postMessage(url);
});
const shared = url => new Promise(done => {
  const worker = new SharedWorker('/worker.js');
  worker.port.onmessage = event => done(event.data); worker.port.postMessage(url);
});
const service = async url => {
  await navigator.serviceWorker.register('/worker.js');
  const ready = await navigator.serviceWorker.ready;
  return new Promise(done => {
    const channel = new MessageChannel();
    channel.port1.onmessage = event => done(event.data);
    ready.active.postMessage(url, [channel.port2]);
  });
};
</script><body></body>'''
WORKER = '''
const load = url => fetch(url, {mode: 'no-cors', cache: 'no-store'})
  .then(response => response.arrayBuffer()).then(() => 'loaded', () => 'blocked');
onmessage = async event => (event.ports[0] || self).postMessage(await load(event.data));
onconnect = event => {
  const port = event.ports[0];
  port.onmessage = async message => port.postMessage(await load(message.data));
};
'''
FRAMED = "<!doctype html><title>FRAMED</title><script>parent.postMessage('here', '*')</script>"
PIXEL = base64.b64decode('R0lGODlhAQABAIAAAAAAAP///yH5BAEAAAAALAAAAAABAAEAAAIBRAA7')
# Everything Chromium's warning page has for going on, by name and by effect.
WAYS_AROUND = '''(async () => {
  if (document.readyState !== 'complete') await new Promise(done => addEventListener('load', done));
  const found = [];
  for (const name of ['certificateErrorPageController', 'securityInterstitialPageController'])
    if (window[name]) found.push(name);
  for (const id of ['proceed-link', 'proceed-button', 'final-paragraph'])
    if (document.getElementById(id)) found.push('#' + id);
  if (/proceed|unsafe/i.test(document.body.textContent)) found.push('text');
  return found;
})()'''
PROCEED = '''(() => {
  for (const key of 'thisisunsafe')
    document.body.dispatchEvent(new KeyboardEvent('keypress',
      {key, charCode: key.charCodeAt(0), keyCode: key.charCodeAt(0), bubbles: true}));
  const link = document.getElementById('proceed-link');
  if (link) link.click();
  for (const name of ['certificateErrorPageController', 'securityInterstitialPageController'])
    if (window[name] && window[name].proceed) window[name].proceed();
  return true;
})()'''


class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        path = urlsplit(self.path).path
        self.server.requests.append(path)
        if self.headers.get('Upgrade', '').lower() == 'websocket':
            accept = hashlib.sha1((self.headers['Sec-WebSocket-Key'] +
                                   '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').encode()).digest()
            self.send_response(101)
            self.send_header('Upgrade', 'websocket')
            self.send_header('Connection', 'Upgrade')
            self.send_header('Sec-WebSocket-Accept', base64.b64encode(accept).decode())
            self.end_headers()
            self.close_connection = True
            return
        body, kind = {
            '/page': (PAGE.encode(), 'text/html; charset=utf-8'),
            '/worker.js': (WORKER.encode(), 'text/javascript'),
            '/frame': (FRAMED.encode(), 'text/html; charset=utf-8'),
            '/image': (PIXEL, 'image/gif'),
        }.get(path, (b'body', 'text/plain'))
        self.send_response(200)
        self.send_header('Content-Type', kind)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_args):
        pass


class Server(http.server.ThreadingHTTPServer):
    """Counts connections and requests: a refusal has the first, never the second."""
    daemon_threads = True

    def __init__(self, address, tls=None, listener=None):
        self.address_family = socket.AF_INET6 if ':' in address else socket.AF_INET
        super().__init__((address, 0), Handler, bind_and_activate=listener is None)
        if listener is not None:
            self.socket.close()
            self.socket = listener
            self.server_name, self.server_port = 'localhost', listener.getsockname()[1]
            self.server_activate()
        self.tls, self.requests, self.connections = tls, [], []

    def finish_request(self, request, client):
        if self.tls:
            self.connections.append(client[0])
            try:
                request = self.tls.wrap_socket(request, server_side=True)
            except OSError:
                return
        with request:
            super().finish_request(request, client)


def certificate(directory):
    path, key = directory / 'certificate.pem', directory / 'fixture-key.pem'
    with (directory / 'certificate.log').open('x') as log:
        subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-sha256', '-days', '2',
                        '-subj', '/CN=localhost', '-addext',
                        f'subjectAltName=DNS:localhost,DNS:{HSTS_HOST},IP:127.0.0.1,IP:127.0.0.2,IP:::1',
                        '-keyout', str(key), '-out', str(path)],
                       stdout=log, stderr=subprocess.STDOUT, check=True, timeout=30)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(path, key)
    return context


@contextmanager
def servers(directory):
    context = certificate(directory)
    opened = dict(plain=Server('127.0.0.1'), first=Server('127.0.0.1', context),
                  second=Server('127.0.0.2', context), sixth=Server('::1', context))
    threads = [threading.Thread(target=server.serve_forever) for server in opened.values()]
    for thread in threads:
        thread.start()
    try:
        yield opened
    finally:
        for server in opened.values():
            server.shutdown()
            server.server_close()
        for thread in threads:
            thread.join()


@contextmanager
def hosts_entry(host=HSTS_HOST):
    """Name a fixture host inside this disposable machine, and remove it again."""
    line = f'127.0.0.1 {host} # alloy-guest-certificate-fixture\n'
    script = '''from pathlib import Path
import sys
p=Path('/etc/hosts'); text=p.read_text(); line=sys.argv[2]
if sys.argv[1]=='add':
    assert line not in text
    p.write_text(text+('' if text.endswith('\\n') else '\\n')+line)
else:
    assert text.count(line)==1
    p.write_text(text.replace(line,''))
'''
    subprocess.run(['sudo', '-n', 'python3', '-c', script, 'add', line], check=True)
    try:
        yield
    finally:
        subprocess.run(['sudo', '-n', 'python3', '-c', script, 'remove', line], check=True)


def visit(guest, view, url):
    """The one completion of an app's navigation."""
    after = guest.command('navigate', view=view, url=url)
    return guest.client.wait('guest', 'load', lambda row: row['view'] == view and row['request'],
                             after=after)['status']


def refused_page(guest, view, url, server, plain):
    """One main-frame refusal, then every known way to go on from there."""
    before = len(server.connections)
    status = visit(guest, view, url)
    assert status == AUTHORITY_INVALID, (url, status)
    assert len(server.connections) > before, 'the refusal must come from a real handshake'
    channel = guest.attach(view)
    seen = channel.evaluate(WAYS_AROUND, awaitPromise=True)
    text = channel.evaluate('document.body.innerText')
    channel.evaluate(PROCEED)
    guest.command('cdp-stop', channel=channel.number)
    channel.closed()
    # An exception that any of it stored would let the next visit through.
    between = visit(guest, view, plain + '/page')
    again = visit(guest, view, url)
    row = dict(url=url, status=status, ways=seen, text=text[:400], between=between, again=again,
               requests=list(server.requests))
    assert not seen, row
    assert between == 200 and again == AUTHORITY_INVALID and not server.requests, row
    return row


def warning_page(guest, view, opened):
    plain = f'http://127.0.0.1:{opened["plain"].server_port}'
    first, sixth = opened['first'], opened['sixth']
    return [refused_page(guest, view, url, server, plain) for url, server in (
        (f'https://127.0.0.1:{first.server_port}/page', first),
        (f'https://localhost:{first.server_port}/page', first),
        (f'https://[::1]:{sixth.server_port}/page', sixth),
        (f'https://{HSTS_HOST}:{first.server_port}/page', first))]


def resources(guest, view, opened):
    """Every kind of request is refused, and the same request over HTTP works."""
    plain, bad = opened['plain'], opened['second']
    # Service workers need a trustworthy origin; loopback is one.
    assert visit(guest, view, f'http://127.0.0.1:{plain.server_port}/page') == 200
    channel = guest.attach(view)
    results = {}
    for kind, path in dict(image='/image', load='/data', frame='/frame', websocket='/socket',
                           dedicated='/worker-data', shared='/shared-data', service='/service-data').items():
        schemes = ('ws', 'wss') if kind == 'websocket' else ('http', 'https')
        control = channel.evaluate(f"{kind}('{schemes[0]}://127.0.0.1:{plain.server_port}{path}')",
                                   awaitPromise=True)
        before = len(bad.connections)
        outcome = channel.evaluate(f"{kind}('{schemes[1]}://127.0.0.2:{bad.server_port}{path}')",
                                   awaitPromise=True)
        results[kind] = dict(control=control, outcome=outcome, handshakes=len(bad.connections) - before)
        assert control == 'loaded' and outcome == 'blocked' and len(bad.connections) > before, (kind, results)
    assert not bad.requests, bad.requests
    guest.command('cdp-stop', channel=channel.number)
    channel.closed()
    return results


def endings(guest, view, opened):
    """The other view and the session are unaffected by a refusal, and end cleanly."""
    plain, bad = opened['plain'], opened['second']
    other = guest.create()
    assert visit(guest, other, f'https://127.0.0.2:{bad.server_port}/page') == AUTHORITY_INVALID
    assert visit(guest, view, f'http://127.0.0.1:{plain.server_port}/page') == 200
    guest.command('close-view', view=other)
    guest.client.wait('guest', 'view-closed', lambda row: row['view'] == other)
    after = guest.command('navigate', view=view, url=f'https://127.0.0.2:{bad.server_port}/page')
    guest.command('close')
    guest.client.closed()
    ended = [row['status'] for row in guest.client.events[after:]
             if row['event'] == 'load' and row['request']]
    assert len(ended) == 1 and ended[0] < 0 and not bad.requests, (ended, bad.requests)
    return dict(closing=ended[0])


def stored_objects(database):
    """How many certificates and trust records an NSS database file holds."""
    with closing(sqlite3.connect(f'file:{database}?immutable=1', uri=True)) as connection:
        return connection.execute('SELECT count(*) FROM nssPublic').fetchone()[0]


def databases(client, evidence):
    """The guest's certificate databases by content, and proof that they are empty."""
    _, _, scratch = scratch_of(snapshot(client.process.pid))
    # Finding none counts only where the guest really keeps its files.
    assert run(['sudo', '-n', 'find', scratch, '-type', 'f'], capture_output=True).stdout.split(), scratch
    paths = run(['sudo', '-n', 'find', scratch, '-name', 'cert*.db'], capture_output=True).stdout.split()
    found = {}
    for path in paths:
        body = subprocess.run(['sudo', '-n', 'cat', path], stdout=subprocess.PIPE, check=True, timeout=20).stdout
        copy = evidence / f'database-{len(list(evidence.glob("database-*")))}.db'
        copy.write_bytes(body)
        assert stored_objects(copy) == 0, path
        found[os.path.relpath(path, scratch)] = hashlib.sha256(body).hexdigest()
    return found


CASES = dict(warning=warning_page, resources=resources, endings=endings)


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
    results = {}
    with servers(evidence) as opened, hosts_entry(), disposable_account(evidence) as (name, home):
        roots = [home, Path('/tmp'), Path('/var/tmp')]
        baseline = root_inventory(roots)
        prefix = ['sudo', '-n', '-u', name, 'env', '-i', 'PATH=/usr/bin:/bin', 'LANG=C.UTF-8',
                  'HOME=' + str(home), 'LD_LIBRARY_PATH=' + str(out)]
        with Client(out, evidence / 'client', launch_prefix=prefix, launch_environment=os.environ,
                    abort_callback=lambda process: abort_account(name, process),
                    command=[str(out / 'alloy_guest_devtools_consumer')]) as client:
            guest = activate(client)
            view = guest.create()
            # A guest has nothing to read a database for, and Alloy creates none.
            assert visit(guest, view, f'https://127.0.0.1:{opened["first"].server_port}/page') == AUTHORITY_INVALID
            before = databases(client, evidence)
            assert not before, before
            for case, check in CASES.items():
                if case == 'endings':
                    assert databases(client, evidence) == before, 'a certificate database appeared'
                results[case] = check(guest, view, opened)
                print('CASE', case, 'passed', flush=True)
            client.finish()
        assert_no_runtime_entries(out)
        inventory_equal(baseline, root_inventory(roots))
        results['databases'] = before
    (evidence / 'result.json').write_text(json.dumps(results, indent=2) + '\n')
    print('GUEST_CERTIFICATE_PASS', flush=True)


if __name__ == '__main__':
    main()
