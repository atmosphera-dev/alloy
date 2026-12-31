#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Prove that the app alone decides about untrusted certificates in a guest.

Order is checked by callbacks and by what the servers received, never by time.
"""
import argparse
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import shutil
import ssl
import threading

from guest_certificate_probe import (
    AUTHORITY_INVALID, HSTS_HOST, WAYS_AROUND, Server, certificate, databases, hosts_entry, visit,
)
from guest_devtools_probe import activate, wait_until
from guest_lock_probe import (
    Members, abort_account, assert_no_runtime_entries, disposable_account, inventory_equal,
    root_inventory,
)
from guest_test_support.fixtures import loopback_socket
from guest_test_support.session import Client, descendants
from workspace import validate_output, workspace_path

REPO = Path(__file__).resolve().parents[1]
WORK = workspace_path(REPO)
ABORTED = -3
# Public names, so that the guest tries HTTPS for their http: addresses.
UPGRADED_HOSTS = ('alloy-refused-fixture.com', 'alloy-accepted-fixture.com')
CALLBACKS = ('certificate', 'certificate-withdrawn', 'load', 'view-ready', 'view-closed', 'closed')


class Fixture:
    """Servers that share one self-signed certificate unless told otherwise."""

    def __init__(self, directory):
        self.directory = directory
        self.context, self.der = self.issue('first')
        self.running = []
        self.plain = self.serve('127.0.0.1')
        self.page = f'http://127.0.0.1:{self.plain.server_port}/page'

    def issue(self, name):
        directory = self.directory / name
        directory.mkdir()
        context = certificate(directory)
        return context, ssl.PEM_cert_to_DER_cert((directory / 'certificate.pem').read_text())

    def serve(self, address, tls=None, listener=None):
        server = Server(address, tls, listener)
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        self.running.append((server, thread))
        return server

    def https(self, address='127.0.0.2'):
        return self.serve(address, self.context)

    def close(self):
        for server, thread in self.running:
            server.shutdown()
            server.server_close()
            thread.join()


@contextmanager
def fixture(directory):
    directory.mkdir()
    opened = Fixture(directory)
    try:
        yield opened
    finally:
        opened.close()


class Driver:
    """The app: one page view under test, and one that only marks progress."""

    def __init__(self, guest, servers):
        self.guest, self.client, self.servers = guest, guest.client, servers
        self.idle = guest.create()

    def tell(self, number, answer):
        """What the request's method returned."""
        after = len(self.client.events)
        self.client.send(json.dumps(dict(op='certificate-answer', id=number, answer=answer)))
        return self.client.wait('guest', 'queued', lambda row: row['op'] == 'certificate-answer',
                                after=after)['ok']

    def handler(self, kind):
        self.guest.command('certificate-handler', handler=kind)
        self.settle()

    def settle(self):
        """Everything the guest did before this has reached the app."""
        assert visit(self.guest, self.idle, self.servers.page) == 200

    def page(self):
        view = self.guest.create()
        return view, self.show(view)

    def show(self, view):
        after = self.guest.command('navigate', view=view, url=self.servers.page)
        # A navigation that this one replaces ends first.
        row = self.client.wait('guest', 'load', lambda row: row['view'] == view and row['request'] and
                               row['status'] != ABORTED, after=after)
        assert row['status'] == 200, row
        return row['document']

    def loaded(self, view, after):
        return self.client.wait('guest', 'load', lambda row: row['view'] == view and row['request'], after=after)

    def question(self, after, **expected):
        return self.client.wait('guest', 'certificate',
                                lambda row: all(row[key] == value for key, value in expected.items()),
                                after=after)

    def either(self, view, after):
        """The next question, or the end of the page's own navigation in |view|."""
        def rows():
            return [row for row in self.callbacks(after) if row['event'] == 'certificate' or
                    row['event'] == 'load' and row['view'] == view and not row['request']]
        while not rows():
            self.settle()
        return rows()[0]

    def withdrawn(self, number, after):
        return self.client.wait('guest', 'certificate-withdrawn', lambda row: row['id'] == number, after=after)

    def callbacks(self, after):
        return [row for row in self.client.events[after:] if row['event'] in CALLBACKS]

    def questions(self, after):
        return [row for row in self.callbacks(after) if row['event'] == 'certificate']

    def start(self, channel, expression, **options):
        """Runs |expression| in the page; its result comes when the page has it."""
        after = len(self.client.events)
        number = channel.send('Runtime.evaluate', expression=expression, returnByValue=True,
                              awaitPromise=True, **options)
        return after, lambda: channel.wait(lambda message: message.get('id') == number,
                                           after)['result']['result'].get('value')


def url_of(server, path, scheme='https', host=None):
    return f'{scheme}://{host or server.server_address[0]}:{server.server_port}{path}'


def main_frame(app):
    """The question names the real connection, and the answer decides the load."""
    results = {}
    for name, address, host in (('address', '127.0.0.1', '127.0.0.1'), ('name', '127.0.0.1', 'localhost'),
                                ('ipv6', '::1', '[::1]')):
        server = app.servers.https(address)
        url = url_of(server, '/page', host=host)
        view, _ = app.page()
        channel = app.guest.attach(view)
        channel.evaluate("void setInterval(() => load('/alive'), 20)")
        after = app.guest.command('navigate', view=view, url=url)
        asked = app.question(after)
        assert asked == dict(asked, view=view, main_frame=True, origin='', scheme='https', host=host,
                             port=server.server_port, address=address, error=AUTHORITY_INVALID,
                             can_accept=True, certificates=[app.servers.der.hex()],
                             fingerprint=hashlib.sha256(app.servers.der).hexdigest()), asked
        # The old page still runs while the app thinks.
        alive = app.servers.plain.requests.count('/alive')
        wait_until(lambda: app.servers.plain.requests.count('/alive') > alive, 'the old page still runs')
        assert app.tell(asked['id'], 'refuse')
        refused = app.loaded(view, after)
        assert refused['status'] == AUTHORITY_INVALID and refused['document'] == asked['document'], refused
        assert channel.evaluate(WAYS_AROUND, awaitPromise=True) == []
        assert not server.requests, server.requests

        after = app.guest.command('navigate', view=view, url=url)
        again = app.question(after)
        assert again['id'] > asked['id'] and app.tell(again['id'], 'accept')
        assert not app.tell(again['id'], 'accept'), 'a second answer'
        assert app.loaded(view, after)['status'] == 200 and server.requests == ['/page']
        assert channel.evaluate('document.title') == 'READY'
        results[name] = dict(question=dict(asked, certificates=len(asked['certificates'])))
    return results


def remembered(app):
    """One answer for the session, until the certificate changes."""
    server = app.servers.https()
    url = url_of(server, '/page')
    first, _ = app.page()
    after = app.guest.command('navigate', view=first, url=url)
    assert app.tell(app.question(after)['id'], 'accept')
    assert app.loaded(first, after)['status'] == 200
    after = len(app.client.events)
    # The server closes every connection, so each load makes a new one.
    connections = len(server.connections)
    other, _ = app.page()
    assert visit(app.guest, first, url) == 200 and visit(app.guest, other, url) == 200
    assert len(server.connections) >= connections + 2 and not app.questions(after)
    # The same host and address on another port is another site.
    second = app.servers.https()
    after = app.guest.command('navigate', view=other, url=url_of(second, '/page'))
    assert app.tell(app.question(after, port=second.server_port)['id'], 'refuse')
    assert app.loaded(other, after)['status'] == AUTHORITY_INVALID
    server.tls, der = app.servers.issue('changed')
    after = app.guest.command('navigate', view=first, url=url)
    asked = app.question(after)
    assert asked['certificates'] == [der.hex()] and app.tell(asked['id'], 'refuse')
    assert app.loaded(first, after)['status'] == AUTHORITY_INVALID
    # The other certificate is still accepted.
    server.tls = app.servers.context
    assert visit(app.guest, first, url) == 200
    return dict(connections=len(server.connections))


def resources(app):
    """Everything a page can load asks with the page's origin."""
    results = {}
    origin = app.servers.page.removesuffix('/page')
    view, _ = app.page()
    channel = app.guest.attach(view)
    for kind, path in dict(image='/image', load='/data', frame='/frame', websocket='/socket',
                           dedicated='/worker-data').items():
        server = app.servers.https()
        scheme = 'wss' if kind == 'websocket' else 'https'
        # Different addresses, so that the page's memory answers none of them.
        first, second = (f"{kind}('{url_of(server, path, scheme)}?{number}')" for number in (1, 2))
        for answer, outcome in (('refuse', 'blocked'), ('accept', 'loaded')):
            document = app.show(view)
            after, result = app.start(channel, first)
            asked = app.question(after)
            assert asked == dict(asked, view=view, document=document, main_frame=False, origin=origin,
                                 scheme=scheme, host='127.0.0.2', port=server.server_port,
                                 address='127.0.0.2', can_accept=True), (kind, asked)
            assert not server.requests and app.tell(asked['id'], answer)
            assert result() == outcome, (kind, answer)
            # Refused, the page is not asked about again. Accepted, neither.
            requests = len(server.requests)
            assert channel.evaluate(second, awaitPromise=True) == outcome
            assert (len(server.requests) > requests) == (answer == 'accept')
            app.settle()
            assert len(app.questions(after)) == 1, (kind, app.questions(after))
        results[kind] = server.requests
    return results


def workers(app):
    """Requests without a page never ask, but use what was accepted."""
    results = {}
    view, _ = app.page()
    channel = app.guest.attach(view)
    for kind in ('shared', 'service'):
        server = app.servers.https()
        expression = f"{kind}('{url_of(server, '/worker-data')}')"
        after = len(app.client.events)
        assert channel.evaluate(expression, awaitPromise=True) == 'blocked'
        app.settle()
        assert not app.questions(after) and server.connections and not server.requests, kind
        after, result = app.start(channel, f"load('{url_of(server, '/data')}')")
        assert app.tell(app.question(after)['id'], 'accept') and result() == 'loaded'
        assert channel.evaluate(expression, awaitPromise=True) == 'loaded'
        results[kind] = server.requests
    return results


def flow(app):
    """Many waiters share one question, and a page can't crowd out another view."""
    first, _ = app.page()
    second, _ = app.page()
    channels = [app.guest.attach(view) for view in (first, second)]
    server = app.servers.https()
    load = f"Promise.all([1, 2, 3, 4, 5].map(n => load('{url_of(server, '/data')}?' + n)))"
    after = len(app.client.events)
    results = [app.start(channel, load)[1] for channel in channels]
    asked = app.question(after)
    wait_until(lambda: len(server.connections) >= 10, 'all requests reach the server')
    app.settle()
    assert len(app.questions(after)) == 1 and app.tell(asked['id'], 'accept')
    assert [result() for result in results] == [['loaded'] * 5] * 2 and len(server.requests) == 10
    app.settle()
    assert len(app.questions(after)) == 1

    crowd = [app.servers.https(f'127.0.0.{number}') for number in range(10, 16)]
    urls = json.dumps([url_of(server, '/data') for server in crowd])
    after, result = app.start(channels[0], f'Promise.all({urls}.map(load))')
    opened = app.question(after, view=first)
    wait_until(lambda: all(server.connections for server in crowd), 'every host was tried')
    before = app.guest.command('navigate', view=second,
                               url=url_of(app.servers.https('127.0.0.20'), '/page'))
    other = app.question(before, view=second)
    app.settle()
    assert [row['view'] for row in app.questions(after)] == [first, second]
    assert app.tell(other['id'], 'accept') and app.loaded(second, before)['status'] == 200
    # One by one, and then all at once.
    assert app.tell(opened['id'], 'accept')
    following = app.question(before, view=first)
    assert app.tell(following['id'], 'refuse-document')
    assert sorted(result()) == ['blocked'] * 5 + ['loaded']
    app.settle()
    assert len(app.questions(after)) == 3
    return dict(hosts=len(crowd))


def two_views(app):
    """What one page refuses does not come back through another view's question."""
    shared, own = app.servers.https(), app.servers.https()
    first, _ = app.page()
    second, _ = app.page()
    after, asking = app.start(app.guest.attach(first), f"load('{url_of(shared, '/data')}')")
    asked = app.question(after, view=first)
    channel = app.guest.attach(second)
    _, waiting = app.start(channel, f"load('{url_of(shared, '/data')}')")
    wait_until(lambda: len(shared.connections) >= 2, 'the second view waits too')
    app.settle()
    assert len(app.questions(after)) == 1
    # Waiting for the other view's answer does not hold back its own question.
    _, refused = app.start(channel, f"load('{url_of(own, '/data')}')")
    other = app.question(after, view=second)
    assert other['port'] == own.server_port and app.tell(other['id'], 'refuse-document')
    assert waiting() == 'blocked' and refused() == 'blocked'
    assert app.tell(asked['id'], 'accept') and asking() == 'loaded'
    assert shared.requests == ['/data'] and not own.requests
    assert channel.evaluate(f"load('{url_of(shared, '/data')}')", awaitPromise=True) == 'blocked'
    app.settle()
    assert len(app.questions(after)) == 2 and shared.requests == ['/data']
    return dict(first=asked['id'], second=other['id'])


def refusals(app):
    """Every way of not accepting is a refusal."""
    server = app.servers.https()
    url = url_of(server, '/page')
    view, _ = app.page()
    results = {}

    def attempt():
        after = app.guest.command('navigate', view=view, url=url)
        return after, app.question(after)
    after, asked = attempt()
    app.tell(asked['id'], 'drop')
    assert app.loaded(view, after)['status'] == AUTHORITY_INVALID
    results['dropped'] = asked['id']

    after, asked = attempt()
    app.handler('none')
    assert app.loaded(view, after)['status'] == AUTHORITY_INVALID
    assert not app.tell(asked['id'], 'accept')
    assert visit(app.guest, view, url) == AUTHORITY_INVALID
    app.settle()
    assert [row['event'] for row in app.callbacks(after)].count('certificate-withdrawn') == 0
    results['no handler'] = asked['id']

    app.handler('ignore')
    after = app.guest.command('navigate', view=view, url=url)
    assert app.loaded(view, after)['status'] == AUTHORITY_INVALID and len(app.questions(after)) == 1
    app.handler('ask')
    assert not server.requests, server.requests
    return results


def fatal(app):
    """HSTS: the app hears of it after the refusal, and can't change it."""
    server = app.servers.https('127.0.0.1')
    view, _ = app.page()
    for _ in range(2):
        after = app.guest.command('navigate', view=view, url=url_of(server, '/page', host=HSTS_HOST))
        asked = app.question(after)
        assert not asked['can_accept'] and asked['host'] == HSTS_HOST and asked['certificates'], asked
        assert not app.tell(asked['id'], 'accept')
        assert app.loaded(view, after)['status'] == AUTHORITY_INVALID and not server.requests
    return dict(question=asked['id'])


def withdrawals(app):
    """A question ends when nobody waits for it, and before the view does."""
    server = app.servers.https()
    url, data = url_of(server, '/page'), url_of(server, '/data')
    view, _ = app.page()
    results = {}

    def ended(number, after):
        app.withdrawn(number, after)
        assert not app.tell(number, 'accept')
        app.settle()
        rows = app.callbacks(after)
        assert [row['id'] for row in rows if row['event'] == 'certificate-withdrawn'] == [number], rows

    def navigation(name, act, statuses):
        after = app.guest.command('navigate', view=view, url=url)
        asked = app.question(after)
        act()
        ended(asked['id'], after)
        found = [row['status'] for row in app.callbacks(after)
                 if row['event'] == 'load' and row['view'] == view and row['request']]
        assert found == statuses, (name, found)
        results[name] = found
    navigation('stop', lambda: app.guest.command('stop', view=view), [ABORTED])
    navigation('replaced', lambda: app.show(view), [ABORTED, 200])

    channel = app.guest.attach(view)
    for name, act in (('page stopped', lambda: app.guest.command('stop', view=view)),
                      ('page replaced', lambda: app.show(view))):
        app.show(view)
        after, _ = app.start(channel, f"load('{data}')")
        asked = app.question(after, view=view)
        act()
        ended(asked['id'], after)
        results[name] = asked['id']

    app.show(view)
    after, _ = app.start(channel, f"load('{data}')")
    asked = app.question(after, view=view)
    with Members(app.client.process.pid) as members:
        members.kill('renderer')
    # All pages end, the one that marks progress too. A load that races with that may
    # end as a crash.
    for gone in (view, app.idle):
        app.client.wait('guest', 'renderer-gone', lambda row, gone=gone: row['view'] == gone, after=after)
    ended(asked['id'], after)
    app.show(view)
    results['renderer gone'] = asked['id']

    # Closing: the withdrawal comes first.
    closing = app.guest.create()
    after = app.guest.command('navigate', view=closing, url=url)
    asked = app.question(after)
    app.guest.command('close-view', view=closing)
    app.client.wait('guest', 'view-closed', lambda row: row['view'] == closing, after=after)
    kinds = [row['event'] for row in app.callbacks(after)
             if row['event'].startswith('certificate') or row.get('view') == closing]
    assert kinds == ['certificate', 'certificate-withdrawn', 'load', 'view-closed'], kinds
    assert not server.requests, server.requests
    results['view closed'] = kinds
    return results


def popups(app):
    """The app hears of a popup's certificate only once it knows the popup."""
    opener, _ = app.page()
    after = app.guest.command('watch-windows', view=opener)
    app.client.wait('guest', 'stream-configured', lambda row: row['view'] == opener, after=after)
    channel = app.guest.attach(opener)
    results = {}
    for attach in (False, True):
        server = app.servers.https()
        after, _ = app.start(channel, f"!!window.open('{url_of(server, '/page')}')", userGesture=True)
        popup = app.client.wait('guest', 'window-open', after=after)['view']
        wait_until(lambda: server.connections, 'the popup reaches the server')
        app.settle()
        assert not app.questions(after), app.questions(after)
        app.guest.command('window-decision', view=popup, attach=attach)
        if attach:
            asked = app.question(after)
            assert asked['view'] == popup and asked['main_frame'] and app.tell(asked['id'], 'accept'), asked
            app.client.wait('guest', 'load', lambda row: row['view'] == popup and row['status'] == 200,
                            after=after)
            kinds = [row['event'] for row in app.callbacks(after) if row.get('view') == popup]
            assert kinds.index('view-ready') < kinds.index('certificate'), kinds
            assert server.requests == ['/page']
        else:
            app.settle()
            assert not app.questions(after) and not server.requests
        results['attached' if attach else 'denied'] = len(server.connections)
    return results


CASES = (main_frame, remembered, resources, workers, flow, two_views, refusals, fatal, withdrawals, popups)


def session_end(client, servers, how):
    """The open question ends before the session does."""
    guest = activate(client)
    guest.command('certificate-handler', handler='ask')
    app = Driver(guest, servers)
    server = servers.https()
    view = guest.create()
    after = guest.command('navigate', view=view, url=url_of(server, '/page'))
    asked = app.question(after)
    guest.command(how)
    client.wait('guest', 'closed', after=after)
    assert not app.tell(asked['id'], 'accept')
    kinds = [row['event'] for row in app.callbacks(after) if row.get('view') != app.idle]
    assert kinds == ['certificate', 'certificate-withdrawn', 'load', 'view-closed', 'closed'], kinds
    assert not server.requests
    return kinds


def documents(client, servers):
    """Stateless with CUT: an answer ends with the document that asked."""
    guest = activate(client, mode='stateless', network='cut')
    guest.command('certificate-handler', handler='ask')
    app = Driver(guest, servers)
    server = servers.https()
    url = url_of(server, '/page')
    view, identities = guest.create(), []
    for _ in range(2):
        after = guest.command('navigate', view=view, url=url)
        asked = app.question(after)
        assert app.tell(asked['id'], 'accept')
        assert app.loaded(view, after)['status'] == 200
        channel = guest.attach(view)
        # The page's own requests are covered.
        assert channel.evaluate("load('/data')", awaitPromise=True) == 'loaded'
        guest.command('cdp-stop', channel=channel.number)
        channel.closed()
        app.settle()
        assert len(app.questions(after)) == 1
        identities.append(asked['document'])
    # Not merged across documents either.
    other = guest.create()
    after = guest.command('navigate', view=other, url=url)
    assert app.tell(app.question(after, view=other)['id'], 'refuse')
    assert app.loaded(other, after)['status'] == AUTHORITY_INVALID
    guest.command('close')
    client.closed()
    assert identities[0] != identities[1]
    return dict(documents=identities)


def renewed(client, servers, trusted, before):
    """The site shows a trusted certificate: what was accepted before is over."""
    guest = activate(client)
    client.stage_guest_certificate(before, 'guest')
    guest.command('certificate-handler', handler='ask')
    app = Driver(guest, servers)
    server = servers.https()
    url = url_of(server, '/page')
    view = guest.create()
    after = guest.command('navigate', view=view, url=url)
    assert app.tell(app.question(after)['id'], 'accept') and app.loaded(view, after)['status'] == 200
    after = len(client.events)
    assert visit(guest, view, url) == 200
    server.tls = trusted
    assert visit(guest, view, url) == 200
    app.settle()
    assert not app.questions(after)
    server.tls = servers.context
    after = guest.command('navigate', view=view, url=url)
    assert app.tell(app.question(after)['id'], 'refuse')
    assert app.loaded(view, after)['status'] == AUTHORITY_INVALID
    guest.command('close')
    client.closed()
    return dict(requests=server.requests)


def upgraded(client, servers, data):
    """An http: address that the guest tries over HTTPS first."""
    guest = activate(client, data=str(data))
    guest.command('certificate-handler', handler='ask')
    app = Driver(guest, servers)
    plain = servers.serve('127.0.0.1', listener=loopback_socket(80))
    secure = servers.serve('127.0.0.1', servers.context, loopback_socket(443))
    results = {}
    view, _ = app.page()
    channel = guest.attach(view)

    def follow(host):
        """The page goes to |host|: a question, or the plain page."""
        app.show(view)
        after, _ = app.start(channel, f"void setTimeout(() => location.href = 'http://{host}/page')")
        return after, app.either(view, after)
    for answer, host in zip(('refuse', 'accept'), UPGRADED_HOSTS):
        # Nothing is upgraded before the guest has read its list of exceptions.
        for _ in range(50):
            after, row = follow(host)
            if row['event'] == 'certificate':
                break
        assert row['event'] == 'certificate', 'the guest never tried HTTPS'
        assert row['main_frame'] and row['host'] == host and row['port'] == 443, row
        plain.requests.clear()
        secure.requests.clear()
        assert app.tell(row['id'], answer)
        loaded = client.wait('guest', 'load', lambda row: row['view'] == view and not row['request'], after=after)
        results[answer] = dict(status=loaded['status'], shown=channel.evaluate('location.protocol'),
                               plain=list(plain.requests), secure=list(secure.requests))
    guest.command('close')
    client.closed()
    assert results == dict(refuse=dict(status=200, shown='http:', plain=['/page'], secure=[]),
                           accept=dict(status=200, shown='https:', plain=[], secure=['/page'])), results
    return results


def list_data(directory):
    """The synthetic lists, with an empty list of sites that need http:."""
    shutil.copytree(REPO / 'tools/testdata/alloy-data', directory)
    (directory / 'lists/local-data/1/https-upgrade-exceptions-list.txt').write_text('exception.test\n')
    return directory


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--case', action='append', choices=[case.__name__ for case in CASES],
                        help='only these cases of the main session; never a full proof')
    args = parser.parse_args()
    out = args.out.resolve()
    validate_output(WORK, out, REPO)
    evidence = args.evidence.resolve()
    assert evidence.is_relative_to(WORK), 'Use the assigned disk-backed guest workspace'
    evidence.mkdir(parents=True, exist_ok=False)
    results = {}

    def passed(name, result):
        results[name] = result
        print('CASE', name, 'passed', flush=True)
    with fixture(evidence / 'servers') as servers, hosts_entry(), hosts_entry(UPGRADED_HOSTS[0]), \
            hosts_entry(UPGRADED_HOSTS[1]), \
            disposable_account(evidence) as (name, home):
        roots = [home, Path('/tmp'), Path('/var/tmp')]
        baseline = root_inventory(roots)
        prefix = ['sudo', '-n', '-u', name, 'env', '-i', 'PATH=/usr/bin:/bin', 'LANG=C.UTF-8',
                  'HOME=' + str(home), 'LD_LIBRARY_PATH=' + str(out)]
        command = [str(out / 'alloy_guest_devtools_consumer')]

        def launch(directory):
            return Client(out, evidence / directory, launch_prefix=prefix, launch_environment=os.environ,
                          abort_callback=lambda process: abort_account(name, process), command=command)
        with launch('decisions') as client:
            guest = activate(client)
            assert client.wait('guest', 'prepared')['certificates'], 'both capability reports'
            guest.command('certificate-handler', handler='ask')
            app = Driver(guest, servers)
            for case in CASES:
                if args.case and case.__name__ not in args.case:
                    continue
                passed(case.__name__, case(app))
                # Decisions live in memory, accepted certificates too.
                assert not databases(client, evidence), 'a certificate database appeared'
            guest.command('close')
            client.closed()
            client.finish()
        if args.case:
            print('SELECTED_CASES_ONLY', flush=True)
            return
        for how in ('close', 'terminate'):
            with launch(how) as client:
                passed('session ' + how, session_end(client, servers, how))
                client.finish()
        with launch('documents') as client:
            passed('documents', documents(client, servers))
            client.finish()
        with launch('upgraded') as client:
            passed('upgraded', upgraded(client, servers, list_data(evidence / 'data')))
            client.finish()
        assert_no_runtime_entries(out)
        inventory_equal(baseline, root_inventory(roots))
        trusted, _ = servers.issue('trusted')
        with Client(out, evidence / 'renewed', command=command,
                    trusted_certificate=servers.directory / 'trusted/certificate.pem') as client:
            passed('renewed', renewed(client, servers, trusted, set(descendants(client.process.pid))))
            client.finish()
    (evidence / 'result.json').write_text(json.dumps(results, indent=2) + '\n')
    print('GUEST_CERTIFICATE_HANDLER_PASS', flush=True)


if __name__ == '__main__':
    main()
