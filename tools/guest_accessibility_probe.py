#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Observe native AX outcomes and real Orca against an app-owned private bus."""
import argparse
from contextlib import contextmanager, nullcontext
from functools import partial
import http.server
import json
import os
from pathlib import Path
import select
import socket
import subprocess
import sys
import threading
import time
from urllib.parse import urlparse, parse_qs

from guest_test_support.display import environment
from guest_test_support.accessibility.display import PrivateDisplay
from guest_test_support.cleanup import cleanup_steps, stop_process
from guest_test_support.session import OwnedProcesses
from workspace import validate_output, workspace_path

REPO = Path(__file__).resolve().parents[1]
WORK = workspace_path(REPO)
SUPPORT = REPO / 'tools/guest_test_support/accessibility'


PARTIAL_TREES = False  # Whether the app of every case takes them.


def app_command(out, partial_trees=None):
    """How to start the app."""
    if partial_trees is None:
        partial_trees = PARTIAL_TREES
    return [str(out / 'alloy_guest_accessibility_consumer'), *(['--partial-trees'] if partial_trees else [])]


class Fixture(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        url = urlparse(self.path)
        if url.path in ('/clicked', '/frame-clicked', '/nested-clicked', '/replacement-clicked',
                        '/focused', '/frame-focused', '/frame-removed', '/text', '/range',
                        '/scrolled', '/settled', '/order'):
            with self.server.lock:
                self.server.receipts.append({'path': url.path, 'query': parse_qs(url.query)})
            self.send_response(204)
            self.end_headers()
        elif url.path == '/when-to-hold':
            self.server.hold_page.wait(600)
            self.send_response(204)
            self.end_headers()
        elif url.path == '/later.html':
            assert self.server.frame_release.wait(120), 'frame was not released'
            super().do_GET()
        elif url.path == '/loading.html' and url.query.startswith('tight'):
            self.send_response(200)
            self.send_header('Content-Type', 'text/html; charset=utf-8')
            self.end_headers()
            self.wfile.write((Path(self.directory) / 'loading.html').read_bytes().rstrip())
        elif url.path == '/half.html':  # The rest of the page does not come.
            self.send_response(200)
            self.send_header('Content-Type', 'text/html; charset=utf-8')
            self.end_headers()
            self.wfile.write(b'<!doctype html><title>AX_LOADING</title>\n<button>Loading button</button>\n<p>Text</p>\n')
            self.wfile.flush()
            self.server.picture_release.wait(600)
        elif url.path == '/late.html':
            self.late(parse_qs(url.query).get('hang', ['nothing'])[0], url.query)
        elif url.path == '/held-picture':
            self.server.picture_release.wait(600)
            self.send_response(204)
            self.end_headers()
        elif url.path == '/hold':
            self.server.page_held.set()
            assert self.server.page_release.wait(120), 'held page was not released'
            self.send_response(204)
            self.end_headers()
        else:
            super().do_GET()


    def late(self, hang, query):
        """late.html with one request at its end that is never answered, or a page of which the rest never comes."""
        body = (Path(self.directory) / 'late.html').read_bytes()
        frame = f'<iframe src="{{}}/late.html?{query}" width="300" height="200"></iframe>\n'
        site = f'http://localhost:{self.server.server_port}'
        body += {
            'nothing': '', 'half': '', 'broken': '',
            'picture': '<img src="/held-picture" width="20" height="20" alt="">\n',
            'style': '<link rel="stylesheet" href="/held-picture">\n<p>After the style sheet</p>\n',
            'script': '<script src="/held-picture"></script>\n<p>After the script</p>\n',
            'frame': '<iframe src="/held-picture" width="300" height="200"></iframe>\n',
            # The page itself has nothing to wait for but its frame, and the frame is such a page.
            'in-frame': frame.format('').replace('in-frame', 'picture'),
            'in-other-site': frame.format(site).replace('in-other-site', 'picture'),
            'whole-frame': frame.format(site).replace('whole-frame', 'nothing').replace('do=', 'held&do='),
        }[hang].encode()
        self.send_response(200)
        self.send_header('Content-Type', 'text/html; charset=utf-8')
        if hang == 'broken':  # The connection ends in the middle.
            self.send_header('Content-Length', str(len(body) + 1000))
        self.end_headers()
        self.wfile.write(body)
        self.wfile.flush()
        if hang == 'half':
            self.server.picture_release.wait(600)
        elif hang == 'broken':
            self.server.page_release.wait(600)
            self.connection.shutdown(socket.SHUT_RDWR)


def changed_tree(copy, tree):
    """The whole tree that a partial one makes of the app's copy, in the order that docs/guest-accessibility.md gives."""
    assert copy['generation'] == tree['generation'], 'a partial tree of another generation'
    nodes = {node['id']: node for node in copy['nodes']}
    for node in tree['removed_nodes']:
        del nodes[node]
    nodes.update({node['id']: node for node in tree['nodes']})
    for node, *bounds in zip(*[iter(tree['moved'])] * 5, strict=True):
        nodes[node] = {**nodes[node], 'bounds': bounds}
    children = [child for node in nodes.values() for child in node['children']]
    assert sorted([tree['root'], *children]) == sorted(nodes), 'the elements are no tree'
    return {**{key: value for key, value in tree.items() if key not in ('partial', 'removed_nodes', 'moved')},
            'nodes': list(nodes.values())}


def take_update(trees, update):
    """What an app does with an update: a snapshot is everything, a delta is the difference.

    Afterwards the update has the whole trees, and |sent| has them as they came."""
    if update['snapshot']:
        trees.clear()
    for tree in update.get('removed', []):
        trees.pop(tree, None)
    update['sent'] = update['trees']
    update['trees'] = [changed_tree(trees[tree['id']], tree) if 'partial' in tree else tree for tree in update['sent']]
    trees.update({tree['id']: tree for tree in update['trees']})


def lines_of(tree):
    return {node['id'] for node in tree['nodes'] if node['role'] == 'inlineTextBox'}


def descriptions(known, updates):
    """For each frame the trees with which it described itself anew, given the trees that were known before.

    Chromium numbers all lines of text anew with every description, and only those of a changed text otherwise. So
    this also sees an answer that was joined with other updates into one snapshot, which lists every frame."""
    lines, found = {tree['id']: lines_of(tree) for tree in known}, {}
    for update in updates:
        for tree in update['trees']:
            now = lines_of(tree)
            if now and not now & lines.get(tree['id'], set()):
                found.setdefault(tree['id'], []).append(tree)
            lines[tree['id']] = now
    return found


class Process:
    def __init__(self, argv, env, evidence, prefix):
        self.log = (evidence / 'process.log').open('xb')
        self.child = subprocess.Popen(argv, cwd=WORK, env=env, stdin=subprocess.PIPE,
                                      stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0)
        self.prefix, self.buffer, self.events = prefix.encode(), b'', []
        self.trees, self.update = {}, None
        self.peers = []

    def send(self, command):
        self.child.stdin.write((json.dumps(command, ensure_ascii=True) + '\n').encode())

    def pump(self, timeout=1):
        if not select.select([self.child.stdout], [], [], timeout)[0]:
            return
        chunk = os.read(self.child.stdout.fileno(), 65536)
        assert chunk, f'consumer exited {self.child.poll()}'
        self.log.write(chunk)
        self.log.flush()
        self.buffer += chunk
        while b'\n' in self.buffer:
            line, self.buffer = self.buffer.split(b'\n', 1)
            if line.startswith(self.prefix):
                event = json.loads(line[len(self.prefix):])
                assert event['event'] not in ('failed', 'unavailable', 'start-unavailable', 'invalid-command'), event
                self.events.append(event)
                if event['event'] == 'update':
                    take_update(self.trees, event)
                    self.update = event

    def wait(self, event, predicate=lambda _: True, after=0, timeout=90):
        deadline = time.monotonic() + timeout
        while True:
            for value in self.events[after:]:
                if value['event'] == event and predicate(value):
                    return value
            assert time.monotonic() < deadline, (event, [
                {key: value.get(key) for key in ('event', 'sequence', 'geometry', 'op', 'outcome') if key in value}
                for value in self.events[-8:]])
            for peer in self.peers:
                peer.pump(0)
            self.pump(min(1, deadline - time.monotonic()))

    def command(self, data, expected='queued'):
        after = len(self.events)
        self.send(data)
        return self.wait(expected, lambda v: expected != 'queued' or v.get('op') == data['op'], after=after)

    def named(self, name):
        for tree in self.trees.values():
            for node in tree['nodes']:
                if node['name'] == name and not node['ignored']:
                    return tree, node
        return None

    def node(self, name):
        deadline = time.monotonic() + 90
        while not self.named(name):
            assert time.monotonic() < deadline, ('missing native node', name)
            self.pump()
        tree, node = self.named(name)
        return {'document': self.update['document'], 'geometry': self.update['geometry'],
                'tree': tree['id'], 'tree_generation': tree['generation'],
                'node': node['id'], 'node_generation': node['generation']}, node

    def placed(self, name):
        """The node once its bounds are known: a frame can come before the page says where it is."""
        self.wait('update', lambda _: self.named(name) and self.named(name)[1]['bounds_available'])
        return self.node(name)

    def absent(self, name):
        deadline = time.monotonic() + 90
        while self.named(name):
            assert time.monotonic() < deadline, ('retired native node remains in current tree', name)
            self.pump()

    def action(self, target, action='default', **details):
        command = dict(target, op='action', action=action, source='agent', value='',
                       anchor=0, focus=0, capture_us='1234567')
        command.update(details)
        after = len(self.events)
        queued = self.command(command)
        assert queued['ok'] and queued['id'] != '0', queued
        receipt = self.wait('interaction', lambda v: v['id'] == queued['id'], after=after)
        assert receipt['source'] == 'agent' and receipt['kind'] == 'ax', receipt
        assert receipt['capture_us'] == '1234567', receipt
        return receipt

    def quiet(self, seconds):
        """Lets time pass, and returns the updates that came meanwhile."""
        before, end = len(self.events), time.monotonic() + seconds
        while (left := end - time.monotonic()) > 0:
            self.pump(left)
        return [event for event in self.events[before:] if event['event'] == 'update']

    def settled(self, seconds=1.5):
        deadline = time.monotonic() + 60
        while self.quiet(seconds):
            assert time.monotonic() < deadline, 'the updates do not end'

    def close(self, endpoints=2):
        if self.child.poll() is None:
            self.send({'op': 'quit'})
        closed = self.wait('closed')
        assert closed['reason'] == 'closed', closed
        assert sum(v['event'] == 'endpoint-closed' for v in self.events) == endpoints, self.events[-8:]
        assert self.child.wait(timeout=60) == 0

    def dispose(self):
        def process():
            if self.child.poll() is None:
                try:
                    self.send({'op': 'quit'})
                    self.child.wait(timeout=60)
                except (OSError, subprocess.TimeoutExpired) as graceful:
                    try:
                        stop_process(self.child)
                    except BaseException as forced:
                        raise BaseExceptionGroup('Consumer graceful and forced cleanup failed', [graceful, forced]) from None
                    raise
        cleanup_steps(process, self.log.close)


def receipt(server, path, query=None):
    with server.lock:
        return any(v['path'] == path and (query is None or v['query'] == query) for v in server.receipts)


def wait_receipt(server, path, client, query=None):
    deadline = time.monotonic() + 60
    while not receipt(server, path, query):
        assert time.monotonic() < deadline, ('missing native page receipt', path, query, server.receipts[-8:])
        client.pump()


def native(out, evidence, base, server):
    evidence.mkdir()
    env = environment(evidence / 'runtime', out)
    client = Process(app_command(out), env, evidence, 'GUEST_AX_EVENT ')
    results = {}
    try:
        assert client.wait('prepared')['accessibility']
        client.wait('ready')
        client.wait('configured')
        assert client.command({'op': 'navigate', 'url': base + '/index.html'})['ok']
        client.wait('load', lambda v: v['status'] == 200)
        button, button_data = client.placed('Native Action')
        child, child_data = client.placed('Frame Action')
        nested, _ = client.node('Nested Action')
        assert button['tree'] != child['tree'], 'cross-frame identity was flattened'
        assert button_data['bounds'] == [40, 80, 180, 40], button_data
        assert child_data['bounds'] == [50, 300, 200, 40], child_data
        results['initial'] = {'button': button, 'bounds': button_data['bounds'], 'frame': child}
        invalid = client.action(dict(button, tree='not-a-native-token'))
        assert invalid['outcome'] == 'rejected:invalid', invalid
        results['malformed_tree'] = invalid
        client.command(dict(button, op='focus'))
        result = client.action(button)
        assert result['outcome'] == 'accepted' and int(result['dispatch_us']) > 0, result
        client.wait('title', lambda v: v['title'] == 'AX_INVOKED')
        client.node('Native action completed')
        wait_receipt(server, '/clicked', client)
        results['default_action'] = result
        text, text_data = client.node('Native text')
        assert text_data['value'] == 'CJK 中文 and emoji 😀', text_data
        focused = client.action(text, 'focus')
        assert focused['outcome'] == 'accepted'
        wait_receipt(server, '/focused', client, {'name': ['Native text']})
        value = 'Native replacement 中文😀'
        assert client.action(text, 'set-value', value=value)['outcome'] == 'accepted'
        client.wait('update', lambda _: client.named('Native text')[1]['value'] == value)
        wait_receipt(server, '/text', client, {'value': [value]})
        results['text'] = {'value': value, 'focus': focused}
        slider, slider_data = client.node('Native range')
        assert slider_data['attributes']['valueForRange'] == 3, slider_data
        increment = client.action(slider, 'increment')
        assert increment['outcome'] == 'accepted', increment
        client.wait('update', lambda _: client.named('Native range')[1]['attributes']['valueForRange'] > 3)
        increased = client.named('Native range')[1]['attributes']['valueForRange']
        wait_receipt(server, '/range', client, {'value': [str(int(increased))]})
        decrement = client.action(slider, 'decrement')
        assert decrement['outcome'] == 'accepted', decrement
        client.wait('update', lambda _: client.named('Native range')[1]['attributes']['valueForRange'] == 3)
        wait_receipt(server, '/range', client, {'value': ['3']})
        results['range_actions'] = {'increment': increment, 'decrement': decrement, 'increased': increased}
        before = len(client.events)
        assert client.command({'op': 'configure', 'width': 800, 'height': 600, 'scale': 1.5})['ok']
        geometry = client.wait('configured', lambda v: v['scale'] == 1.5, after=before)
        client.wait('update', lambda v: v['geometry'] == geometry['geometry'] and
                    client.named('Native action completed') is not None and
                    client.named('Native action completed')[1]['bounds_available'], after=before)
        _, scaled_button = client.node('Native action completed')
        assert scaled_button['bounds_available'] and scaled_button['bounds'] == [40, 80, 180, 40], scaled_button
        stale = client.action(text, 'focus')
        assert stale['outcome'].startswith('rejected:'), stale
        results['stale_geometry'] = stale
        options, _ = client.node('Native options')
        before = len(client.events)
        assert client.action(options)['outcome'] == 'accepted'
        popup = client.wait('popup', lambda v: v['visible'] and v['width'] > 0 and v['height'] > 0, after=before)
        client.wait('update', lambda v: v['geometry'] == popup['geometry'] and
                    client.named('Native options') is not None and
                    client.named('Native options')[1]['bounds_available'], after=before)
        assert client.action(options, 'focus')['outcome'].startswith('rejected:')
        results['popup'] = popup
        current, _ = client.node('Native options')
        before = len(client.events)
        client.command(dict(current, op='pointer', action='down', x=0, y=0))
        hidden = client.wait('popup', lambda v: not v['visible'], after=before)
        client.wait('update', lambda v: v['geometry'] == hidden['geometry'] and
                    client.named('Native options') is not None and
                    client.named('Native options')[1]['bounds_available'], after=before)
        current, _ = client.node('Native options')
        client.command(dict(current, op='pointer', action='up', x=0, y=0))
        current, _ = client.node('Native text')
        before = len(client.events)
        client.command(dict(current, op='wheel', delta=-120))
        client.wait('update', lambda _: client.named('Native action completed')[1]['bounds'][1] < 80,
                    after=before)
        results['scroll_bounds'] = client.named('Native action completed')[1]['bounds']
        assert client.named('Frame Action')[1]['bounds'][1] < 300, client.named('Frame Action')
        retire, _ = client.node('Retire frame')
        assert client.action(retire)['outcome'] == 'accepted'
        retired_child, _ = client.node('Replacement Action')
        stale = client.action(dict(child, geometry=client.update['geometry']), 'default')
        assert stale['outcome'].startswith('rejected:'), stale
        assert not receipt(server, '/frame-clicked')
        results['stale_frame'] = stale
        nested_stale = client.action(dict(nested, geometry=client.update['geometry']), 'default')
        assert nested_stale['outcome'].startswith('rejected:'), nested_stale
        assert not receipt(server, '/nested-clicked')
        results['stale_descendant'] = nested_stale
        remove, _ = client.node('Remove frame')
        assert client.action(remove)['outcome'] == 'accepted'
        wait_receipt(server, '/frame-removed', client)
        client.absent('Replacement Action')
        removed = client.action(dict(retired_child, geometry=client.update['geometry']))
        assert removed['outcome'].startswith('rejected:'), removed
        assert not receipt(server, '/replacement-clicked')
        results['removed_frame'] = removed
        old, _ = client.node('Native action completed')
        before = len(client.events)
        assert client.command({'op': 'resync'})['ok']
        resync = client.wait('update', lambda v: v['snapshot'], after=before)
        results['resync'] = {'sequence': resync['sequence'], 'trees': len(resync['trees'])}
        before = len(client.events)
        assert client.command({'op': 'navigate', 'url': base + '/replacement.html'})['ok']
        loaded = client.wait('load', lambda v: v['status'] == 200 and v['document'] != old['document'], after=before)
        client.wait('update', lambda v: v['document'] == loaded['document'], after=before)
        replacement, _ = client.node('Replacement Action')
        refused = client.action(old)
        assert refused['outcome'] != 'accepted', refused
        assert not receipt(server, '/replacement-clicked')
        results['stale_document'] = refused
        assert replacement['document'] != old['document']
        client.close()
        return results
    finally:
        client.dispose()


def starts(out, evidence, url, views):
    """Endpoints started right behind a navigation all serve the page it leads to."""
    evidence.mkdir()
    client = Process([*app_command(out), '--navigate-first', url],
                     environment(evidence / 'runtime', out), evidence, 'GUEST_AX_EVENT ')
    results = {}
    try:
        for view, button in views:
            def of_view(value):
                return value['view'] == view
            tree = client.wait('start-tree', lambda v: of_view(v) and v['name'] == button)
            client.wait('start-configured', lambda v: of_view(v) and (v['width'], v['height']) == (640, 480))
            client.wait('start-frame', lambda v: of_view(v) and v['document'] == tree['document'])
            client.wait('start-media', of_view)
            if button != 'Open popup':
                client.wait('start-menu', of_view)
            results[view] = tree
        client.close(endpoints=0)
        # Every view has stream, accessibility, integration and media.
        assert sum(v['event'] == 'start-endpoint-closed' for v in client.events) == 4 * len(views), client.events[-8:]
        return results
    finally:
        client.dispose()


def scroll_visible(out, evidence, base, server):
    """The element ends inside the visible area; one that is visible already does not move."""
    evidence.mkdir()
    client = Process(app_command(out),
                     environment(evidence / 'runtime', out), evidence, 'GUEST_AX_EVENT ')
    results = {}
    try:
        client.wait('ready')
        assert client.command({'op': 'navigate', 'url': base + '/scroll.html'})['ok']
        client.wait('load', lambda v: v['status'] == 200)
        visible, _ = client.node('Visible button')
        assert client.action(visible, 'scroll-visible')['outcome'] == 'accepted'
        # Both actions take the same pipe, so the click follows the scroll request.
        assert client.action(visible)['outcome'] == 'accepted'
        wait_receipt(server, '/settled', client, {'scrolls': ['0']})
        for area, name in (('box', 'Boxed button'), ('page', 'Far button')):
            target, _ = client.node(name)
            results[area] = client.action(target, 'scroll-visible')
            assert results[area]['outcome'] == 'accepted', results[area]
            wait_receipt(server, '/scrolled', client, {'area': [area], 'visible': ['true']})
        client.close()
        return results
    finally:
        client.dispose()


def many_frames(out, evidence, base, server):
    """Every frame describes itself, also after two changes of geometry that a busy page sees at once."""
    evidence.mkdir()
    client = Process(app_command(out),
                     environment(evidence / 'runtime', out), evidence, 'GUEST_AX_EVENT ')
    names = ['Hold page'] + [f'Frame button {i}' for i in range(1, 61)]
    try:
        client.wait('ready')
        assert client.command({'op': 'navigate', 'url': base + '/frames.html'})['ok']
        client.wait('load', lambda v: v['status'] == 200)
        for round in range(5):
            for name in names:
                client.node(name)
            server.page_held.clear()
            server.page_release.clear()
            assert client.action(client.node('Hold page')[0])['outcome'] == 'accepted'
            assert server.page_held.wait(60), 'the page did not ask to be held'
            for width in (700, 800):
                before = len(client.events)
                assert client.command({'op': 'configure', 'width': width, 'height': 600, 'scale': 1.0})['ok']
                geometry = client.wait('configured', lambda v: v['width'] == width, after=before)
            server.page_release.set()
            client.wait('update', lambda v: v['geometry'] == geometry['geometry'], after=before)
            for name in names:
                client.node(name)
        client.close()
        return {'rounds': 5, 'frames': len(names) - 1}
    finally:
        server.page_release.set()
        client.dispose()


def one_frame(out, evidence, base):
    """A frame that navigates describes itself again. The others stay known, and what the app knows of them stays valid."""
    evidence.mkdir()
    client = Process(app_command(out),
                     environment(evidence / 'runtime', out), evidence, 'GUEST_AX_EVENT ')
    names = ['Hold page', 'Change frame'] + [f'Frame button {i}' for i in range(2, 61)]
    try:
        client.wait('ready')
        assert client.command({'op': 'navigate', 'url': base + '/frames.html'})['ok']
        client.wait('load', lambda v: v['status'] == 200)
        known = {name: client.node(name)[0] for name in names}
        client.node('Frame button 1')
        before = len(client.events)
        held = dict(client.trees)
        for change in range(1, 6):
            assert client.action(known['Change frame'])['outcome'] == 'accepted'
            client.node(f'Changed button {change}')
        updates = [event for event in client.events[before:] if event['event'] == 'update']
        kept = {node['tree'] for node in known.values()}
        for update in updates:
            take_update(held, update)
            missing = kept - set(held)
            assert not missing, (len(missing), 'frames went although another one navigated')
        assert {name: client.node(name)[0] for name in names} == known
        assert client.action(known['Frame button 60'])['outcome'] == 'accepted'
        client.close()
        return {'updates': len(updates), 'frames': len(kept)}
    finally:
        client.dispose()


def loading_page(out, evidence, base, server, rounds=3):
    """A page whose load never ends describes itself, tells what changes, and does so each time it is asked.

    It ends with a line break, as most pages do: after white space Chromium waits for more content. Every part
    runs, also after another one failed. A page with ?tight has no white space at its end."""
    evidence.mkdir()
    button = 'Loading button'

    def load(client, path):
        before = len(client.events)
        assert client.command({'op': 'navigate', 'url': base + path})['ok']
        client.wait('title', lambda v: v['title'] == 'AX_LOADING', after=before)

    def described(client, after, **update):
        client.wait('update', lambda v: all(v[key] == value for key, value in update.items()) and
                    client.named(button), after=after)

    def arrives(client):
        load(client, '/loading.html')
        client.node(button)

    def changes(client):
        load(client, '/loading.html?changing')
        client.node('Changed 10')

    def asked(client, path):
        load(client, path)
        client.node(button)
        for _ in range(rounds):
            before = len(client.events)
            assert client.command({'op': 'configure', 'width': 800, 'height': 600, 'scale': 1.0})['ok']
            geometry = client.wait('configured', after=before)
            described(client, before, geometry=geometry['geometry'])
        for turn in range(rounds):
            load(client, f'{path}&{turn}')
            client.node(button)
            server.page_held.clear()
            before = len(client.events)
            queued = client.command({'op': 'navigate', 'url': base + '/hold'})
            assert queued['ok'] and server.page_held.wait(60), 'the navigation did not reach the server'
            assert client.command({'op': 'stop'})['ok']
            # The load of the page that is there ends, too, and is reported first.
            ended = client.wait('load', lambda v: v['request'] == queued['id'], after=before)
            assert ended['status'] == -3, ended
            described(client, before, document=ended['document'])

    def configured_and_stopped(client):
        asked(client, '/loading.html?')

    def without_white_space(client):
        asked(client, '/loading.html?tight')

    def half_a_page(client):
        asked(client, '/half.html?')

    def started_late(client):
        load(client, '/loading.html')
        assert client.command({'op': 'start-accessibility'})['ok']
        client.node(button)
    failures = {}
    server.page_release.clear()
    for part in (arrives, changes, configured_and_stopped, without_white_space, half_a_page, started_late):
        directory = evidence / part.__name__
        directory.mkdir()
        client = Process([*app_command(out),
                          *(['--start-late'] if part is started_late else [])],
                         environment(directory / 'runtime', out), directory, 'GUEST_AX_EVENT ')
        try:
            client.wait('ready')
            part(client)
            assert not any(value['event'] == 'load' and value['status'] == 200 for value in client.events), 'a load ended'
            client.close()
        except AssertionError as error:
            failures[part.__name__] = str(error)[:300]
        finally:
            client.dispose()
        print('LOADING', part.__name__, 'failed' if part.__name__ in failures else 'passed', flush=True)
    server.page_release.set()
    assert not server.picture_release.is_set()
    assert not failures, failures
    return {'rounds': rounds}


class LatePage:
    """late.html in a guest of its own, and what the app has of it."""

    def __init__(self, out, evidence, base, server):
        evidence.mkdir()
        self.server, self.base, self.count = server, base, 0
        for event in (server.page_held, server.page_release, server.hold_page):
            event.clear()
        self.client = Process(app_command(out),
                              environment(evidence / 'runtime', out), evidence, 'GUEST_AX_EVENT ')
        self.client.wait('ready')

    def load(self, do, hang='picture', gap=100):
        """Shows a new page. Nothing in it or in the tree is left from the one before."""
        with self.server.lock:
            self.server.receipts.clear()
        self.count += 1
        before = len(self.client.events)
        queued = self.client.command({'op': 'navigate', 'url':
                                      f'{self.base}/late.html?hang={hang}&do={do}&gap={gap}&run={self.count}'})
        assert queued['ok'], queued
        title = self.client.wait('title', lambda v: v['title'] == 'AX_LATE', after=before)
        self.client.wait('update', lambda v: v['document'] == title['document'] and
                         self.client.named('Late button'), after=before)
        return before

    def has(self, name, seconds=8):
        """Does the app get to know it? Nothing asks the page again meanwhile."""
        return self.true(lambda: self.client.named(name) is not None, seconds)

    def true(self, state, seconds=8):
        deadline = time.monotonic() + seconds
        while not state():
            if time.monotonic() > deadline:
                return False
            self.client.pump(0.2)
        return True

    def quiet(self, seconds):
        return self.client.quiet(seconds)

    def settled(self, seconds=1.5):
        self.client.settled(seconds)

    def loaded(self, only=None):
        trees = [tree for tree in self.client.trees.values() if only in (None, tree['id'])]
        return bool(trees) and all(tree['loaded'] for tree in trees)

    def dispose(self):
        for event in (self.server.page_release, self.server.hold_page):
            event.set()
        self.client.dispose()


def updates_while_loading(out, evidence, base, server, rounds=15):
    """The last state of a page arrives while its load hangs, without a question from the app. Every part runs."""
    evidence.mkdir()
    results = {}

    def part(name, run, times=rounds, busy=False):
        with busy_machine() if busy else nullcontext():
            page = LatePage(out, evidence / name, base, server)
            try:
                good = sum(bool(run(page)) for _ in range(times))
                page.client.close()
            finally:
                page.dispose()
        results[name] = [good, times]
        print('LATE', name, f'{good} of {times}', flush=True)

    def two(hang, gap, do='two', arrives=lambda page: page.has('Later')):
        def run(page):
            page.load(do, hang, gap)
            return page.has('Early', 30) and arrives(page)
        return run

    def area(page):
        return page.true(lambda: page.client.named('Late area')[1]['bounds'][0] == 300)

    def typed(page):
        page.load('typed')
        page.settled()
        field, _ = page.client.node('Late field')
        assert page.client.action(field, 'focus')['outcome'] == 'accepted'
        for letter in 'abcdefghij':
            assert page.client.command({'op': 'text', 'text': letter, 'document': field['document'],
                                        'geometry': field['geometry']})['ok']
            page.quiet(0.05)
        return (page.true(lambda: page.client.named('Late field')[1]['value'] == 'abcdefghij') and
                page.has('Mirror abcdefghij'))

    def opened_list(page):
        """The list has a document of its own, and the page takes its changes along."""
        page.load('still')
        page.settled()
        field, _ = page.client.node('Late list')
        before = len(page.client.events)
        assert page.client.action(field)['outcome'] == 'accepted'
        shown = page.client.wait('popup', lambda v: v['visible'] and v['width'] > 0, after=before)
        page.settled()

        def press(key, native):
            for up in (False, True):
                assert page.client.command({'op': 'key', 'key': key, 'native': native, 'modifiers': 0, 'up': up,
                                            'document': field['document'], 'geometry': shown['geometry']})['ok']

        def chosen(option):
            return page.true(lambda: page.client.named('Late list')[1]['value'] == option)
        press(40, 116)
        there = chosen('Second option')
        press(38, 111)
        return there and chosen('First option')

    def rate(page):
        before = page.load('busy')
        arrived = page.true(lambda: receipt(server, '/order', {'step': ['busy']}), 90) and page.has('Later')
        times = [int(event['capture_us']) for event in page.client.events[before:]
                 if event['event'] == 'update' and any(node['name'].startswith('Busy ')
                                                       for tree in event['trees'] for node in tree['nodes'])]
        # The page waits 350 ms after the browser has taken an update. Those that ran together count, too.
        least = (times[-1] - times[0]) / 350000 + 2 if times else 0
        print('LATE rate', len(times), 'updates in', (times[-1] - times[0]) / 1e6 if times else 0, 's', flush=True)
        return arrived and len(times) <= least

    def still(page):
        page.load('still')
        page.settled()
        return not page.quiet(10)

    for busy in (False, True):
        load = '-busy' if busy else ''
        part('100ms' + load, two('picture', 100), busy=busy)
        part('1000ms' + load, two('picture', 1000), busy=busy)
        part('no-picture' + load, two('nothing', 100), busy=busy)
    for hang in ('style', 'script', 'frame', 'half', 'in-frame', 'in-other-site'):
        part(hang, two(hang, 100), 5)
    part('unseen', two('picture', 100, 'unseen'), 5)
    part('unseen-later', two('picture', 1000, 'unseen'), 5)
    part('moved', two('picture', 100, 'moved', area), 5)
    part('moved-later', two('picture', 1000, 'moved', area), 5)
    part('typed', typed, 5)
    part('list', opened_list, 5)
    part('rate', rate, 3)
    part('still', still, 1)
    assert all(good == times for good, times in results.values()), results
    return results


def ended_loads(out, evidence, base, server, rounds=30):
    """After a load has ended, in whatever way, the last tree says so. Every part runs."""
    evidence.mkdir()
    results = {}

    def part(name, end, hang, do='still', times=rounds, all_frames=True):
        page = LatePage(out, evidence / name, base, server)
        good = 0
        try:
            for turn in range(times):
                server.page_release.clear()
                page.load(do, hang)
                end(page, turn)
                only = None if all_frames else page.client.update['root_tree']
                arrived = page.true(lambda: page.loaded(only), 5)
                page.quiet(0.5)
                good += arrived and page.loaded(only)
            page.client.close()
        finally:
            page.dispose()
        results[name] = [good, times]
        print('ENDED', name, f'{good} of {times}', flush=True)

    def stop(page):
        assert page.client.command({'op': 'stop'})['ok']

    def quiet_stop(page, _):
        page.settled(1)
        stop(page)

    def early_stop(page, turn):
        page.quiet(turn % 10 / 20)
        stop(page)

    def soon_after_a_change(page, _):
        assert page.has('Early', 30)
        page.quiet(0.12)
        stop(page)

    def by_the_page(page, _):
        assert page.true(lambda: receipt(server, '/order', {'step': ['stopped']}), 30)

    def error(page, _):
        page.settled(1)
        server.page_release.set()

    part('half', quiet_stop, 'half')
    part('half-early', early_stop, 'half')
    part('picture', quiet_stop, 'picture', times=10)
    part('changed', soon_after_a_change, 'picture', 'two', times=10)
    part('page-half', by_the_page, 'half', 'stop')
    part('page-picture', by_the_page, 'picture', 'stop', times=10)
    part('frame', quiet_stop, 'in-frame', times=10)
    # Chromium stops the process of the page only. A frame from another site goes on, and says so.
    part('other-site', quiet_stop, 'in-other-site', times=10, all_frames=False)
    part('error', error, 'broken')
    assert all(good == times for good, times in results.values()), results
    return results


def paused_updates(out, evidence, base, server, rounds=1000):
    """While the app has paused the updates none comes. After it goes on it has the page as it is then. Every part runs."""
    evidence.mkdir()
    results, failures = {}, {}

    def elements(trees):
        """Each element of each frame, but for the lines of a text, which are made anew with every description."""
        return {(tree['id'], tree['generation'], node['id'], node['generation'])
                for tree in trees for node in tree['nodes'] if node['role'] != 'inlineTextBox'}

    def pause(page):
        """Returns a check that nothing has come since, which first gives late ones two seconds."""
        assert page.client.command({'op': 'pause'})['ok']
        page.quiet(1)  # Those on their way.
        since = len(page.client.events)

        def silent():
            page.quiet(2)
            assert not any(event['event'] == 'update' for event in page.client.events[since:]), 'an update came while paused'
        return silent

    def resume(page, count=1):
        """The first update after it."""
        before = len(page.client.events)
        for _ in range(count):
            assert page.client.command({'op': 'resume'})['ok']
        first = page.client.wait('update', after=before)
        assert first['snapshot'], 'the first update after a pause is no snapshot'
        return first

    def names(update):
        return {node['name'] for tree in update['trees'] for node in tree['nodes']}

    def changes(page):
        page.load('twenty', 'nothing')
        page.settled()
        known = elements(page.client.trees.values())
        target, _ = page.client.node('Late button')
        button = tuple(target[key] for key in ('tree', 'tree_generation', 'node', 'node_generation'))
        silent = pause(page)
        server.hold_page.set()
        assert page.true(lambda: receipt(server, '/order', {'step': ['twenty']}), 30)
        silent()
        first = resume(page)
        assert 'Change 20' in names(first), 'the page of before'
        # The text has other elements now, everything else is what it was.
        assert len(elements(first['trees']) & known) >= len(known) - 1, 'elements have another identity'
        assert button in elements(first['trees']), 'the button has another identity'

    def nothing_new(page):
        page.load('still', 'nothing')
        page.settled()
        known = elements(page.client.trees.values())
        assert elements(resume(page)['trees']) == known  # Without a pause.
        pause(page)()
        assert elements(resume(page, 3)['trees']) == known

    def other_page(page):
        page.load('still', 'nothing')
        page.settled()
        silent = pause(page)
        before = len(page.client.events)
        assert page.client.command({'op': 'navigate', 'url': f'{base}/replacement.html'})['ok']
        loaded = page.client.wait('load', lambda v: v['status'] == 200, after=before)
        assert page.client.command({'op': 'configure', 'width': 700, 'height': 500, 'scale': 1.0})['ok']
        geometry = page.client.wait('configured', lambda v: v['width'] == 700, after=before)
        silent()
        first = resume(page)
        assert (first['document'], first['geometry']) == (loaded['document'], geometry['geometry']), first
        assert 'Replacement Action' in names(first) and 'Late button' not in names(first), names(first)
        assert page.client.node('Replacement Action')[1]['bounds_available']

    def page_before(page):
        """Back to a page that Chromium has kept."""
        page.load('still', 'nothing')
        page.client.command({'op': 'navigate', 'url': f'{base}/replacement.html'})
        page.client.node('Replacement Action')
        page.settled()
        silent = pause(page)
        before = len(page.client.events)
        assert page.client.command({'op': 'back'})['ok']
        loaded = page.client.wait('load', after=before)
        silent()
        first = resume(page)
        assert first['document'] == loaded['document'] and 'Late button' in names(first), names(first)

    def crash(page):
        page.load('still', 'nothing')
        page.settled()
        silent = pause(page)
        processes = OwnedProcesses(page.client.child.pid, out)
        try:
            processes.kill_all('renderer')
        finally:
            processes.close()
        silent()
        assert not resume(page)['trees']
        page.load('still', 'nothing')
        page.client.node('Late button')

    def action(page):
        page.load('still', 'nothing')
        page.settled()
        button, _ = page.client.node('Late button')
        silent = pause(page)
        assert page.client.action(button)['outcome'] == 'accepted'
        assert page.true(lambda: receipt(server, '/order', {'step': ['pressed']}), 30)
        assert page.client.action(dict(button, node_generation='999'))['outcome'] == 'rejected:stale-node'
        silent()
        resume(page)

    def resync_while_paused(page):
        page.load('still', 'whole-frame')
        page.settled()
        silent = pause(page)
        for _ in range(3):
            assert page.client.command({'op': 'resync'})['ok']
        silent()
        known = list(page.client.trees.values())
        assert len(known) == 2, len(known)
        assert set(descriptions(known, [resume(page), *page.quiet(3)])) == {tree['id'] for tree in known}, \
            'not every frame answered'

    def often(page):
        """The last call counts, whatever else happens meanwhile."""
        page.load('always', 'nothing')
        for turn in range(rounds):
            page.client.send({'op': 'resume' if turn % 2 else 'pause'})
            if turn % 200 == 50:
                page.client.send({'op': 'configure', 'width': 700 + turn // 10, 'height': 600, 'scale': 1.0})
            if turn % 200 == 100:
                page.client.send({'op': 'navigate', 'url': f'{base}/late.html?hang=nothing&do=always&again={turn}'})
            if turn == rounds // 2:
                processes = OwnedProcesses(page.client.child.pid, out)
                processes.kill_all('renderer')
                processes.close()
            page.client.pump(0.003)
        # A navigation that meets a page whose process has just ended is given up. That is not what this is about.
        page.client.command({'op': 'resume'})

        def open_requests():
            return ({event['id'] for event in page.client.events if event['event'] == 'queued' and event['op'] == 'navigate'} -
                    {event['request'] for event in page.client.events if event['event'] == 'load'})
        assert page.true(lambda: not open_requests(), 90), open_requests()
        page.quiet(1)
        after = len(page.client.events)
        page.client.command({'op': 'navigate', 'url': f'{base}/late.html?hang=nothing&do=always&last'})
        page.client.wait('load', lambda v: v['status'] == 200, after=after)
        page.client.wait('update', lambda _: page.client.named('Late button'), after=after)

        def count(trees):
            return max((int(node['name'].split()[1]) for tree in trees for node in tree['nodes']
                        if node['name'].startswith('Always ')), default=0)
        first = count(page.client.trees.values())
        assert page.true(lambda: count(page.client.trees.values()) > first + 20, 30), 'the updates have stopped'
        silent = pause(page)
        last = count(page.client.trees.values())
        silent()
        assert count(resume(page)['trees']) > last, 'the page of before'
        return {'snapshots': sum(event['event'] == 'update' and event['snapshot'] for event in page.client.events)}

    for part in (changes, nothing_new, other_page, page_before, crash, action, resync_while_paused, often):
        page = LatePage(out, evidence / part.__name__, base, server)
        try:
            results[part.__name__] = part(page)
            page.client.close()
        except AssertionError as error:
            failures[part.__name__] = str(error)[:300]
        finally:
            page.dispose()
        print('PAUSED', part.__name__, failures.get(part.__name__, results.get(part.__name__, 'ok') or 'ok'), flush=True)
    assert not failures, failures
    return results


def resync(out, evidence, base, server):
    """The app gets what Alloy has at once, and from each frame that can answer what it shows now."""
    evidence.mkdir()
    results, failures = {}, {}

    def asked(page, times=1, pause=0.0):
        """The first snapshot, all updates and what each frame has answered."""
        before, known = len(page.client.events), list(page.client.trees.values())
        for _ in range(times):
            assert page.client.command({'op': 'resync'})['ok']
            page.quiet(pause)
        first = page.client.wait('update', lambda v: v['snapshot'], after=before)
        updates = [event for event in page.client.events[before:] if event['event'] == 'update'] + page.quiet(3)
        return first, updates, descriptions(known, updates)

    def quiet_page(page):
        page.load('still', 'whole-frame')
        page.settled()
        def elements():
            """Each element of each frame. The lines of a text are made anew with every description."""
            return {(tree['id'], tree['generation'], node['id'], node['generation'], node['name'])
                    for tree in page.client.trees.values() for node in tree['nodes'] if node['role'] != 'inlineTextBox'}
        known, before = set(page.client.trees), elements()
        assert len(known) == 2, known
        first, updates, answers = asked(page)
        assert {tree['id'] for tree in first['trees']} == known, 'not all that Alloy has came at once'
        assert set(answers) == known, ('not every frame answered', len(answers))
        assert elements() == before, 'the elements that the app knows are others now'
        return len(updates)

    def loading_page(page):
        page.load('still', 'picture')
        page.settled()
        _, updates, answers = asked(page)
        assert answers, 'the page did not answer'
        return len(updates)

    def changed_page(page):
        page.load('two', 'picture')
        assert page.has('Early', 30) and page.true(lambda: receipt(server, '/order', {'step': ['later']}), 30)
        _, updates, answers = asked(page)
        assert answers, 'the page did not answer'
        first = answers[page.client.update['root_tree']][0]
        assert any(node['name'] == 'Later' for node in first['nodes']), 'an old page answered'
        return len(updates)

    def many(page, pause):
        page.load('still', 'whole-frame')
        page.settled()
        _, updates, answers = asked(page, 20, pause)
        assert set(answers) == set(page.client.trees), 'not every frame answered'
        return {'snapshots': sum(update['snapshot'] for update in updates),
                'answers': max(len(trees) for trees in answers.values())}

    def in_a_row(page):
        numbers = many(page, 0)
        assert numbers['answers'] <= 3, numbers
        return numbers

    def in_a_second(page):
        numbers = many(page, 0.05)
        assert numbers['answers'] <= 5, numbers  # At most one in 350 ms.
        return numbers

    def held_frame(page):
        page.load('still', 'whole-frame')
        page.settled()
        known = set(page.client.trees)
        page_tree = page.client.update['root_tree']
        server.hold_page.set()
        assert server.page_held.wait(60), 'the frame did not ask to be held'
        first, _, answers = asked(page, 20)
        assert {tree['id'] for tree in first['trees']} == known, 'a frame that hangs went away'
        assert set(answers) == {page_tree}, 'the page did not answer beside its frame'
        assert set(page.client.trees) == known, 'a frame that hangs went away'
        before, trees = len(page.client.events), list(page.client.trees.values())
        server.page_release.set()
        frame_tree = (known - {page_tree}).pop()

        def late():
            return descriptions(trees, [event for event in page.client.events[before:] if event['event'] == 'update'])
        assert page.true(lambda: frame_tree in late(), 30), 'the frame did not answer when it went on'
        page.quiet(3)
        assert len(late()[frame_tree]) <= 3, len(late()[frame_tree])
        return {'late answers': len(late()[frame_tree])}

    def killed_page(page):
        page.load('still', 'nothing')
        page.settled()
        processes = OwnedProcesses(page.client.child.pid, out)
        try:
            processes.kill_all('renderer')
        finally:
            processes.close()
        page.settled()
        _, updates, _ = asked(page, 20)
        assert not page.client.trees and len(updates) <= 20, (len(page.client.trees), len(updates))
        page.load('still', 'nothing')
        page.settled()
        assert asked(page)[2], 'the new page did not answer'
        return len(updates)

    for part in (quiet_page, loading_page, changed_page, in_a_row, in_a_second, held_frame, killed_page):
        page = LatePage(out, evidence / part.__name__, base, server)
        try:
            results[part.__name__] = part(page)
            page.client.close()
        except AssertionError as error:
            failures[part.__name__] = str(error)[:300]
        finally:
            page.dispose()
        print('RESYNC', part.__name__, failures.get(part.__name__, results.get(part.__name__)), flush=True)
    assert not failures, failures
    return results


def partial_trees(out, evidence, base, server, rounds=8):
    """Pages that change at random, for both kinds of app, quick and slow: after each round the copy that the app made
    of the updates is what a snapshot says. Every part runs."""
    evidence.mkdir()
    results, failures = {}, {}

    def in_order(trees):
        return {tree['id']: {**tree, 'nodes': {node['id']: node for node in tree['nodes']}} for tree in trees}

    def difference(copy, snapshot):
        """Names one, as the whole of it is too long to read."""
        if set(copy) != set(snapshot):
            return 'other trees', sorted(copy), sorted(snapshot)
        for name, tree in snapshot.items():
            fields = {key for key in tree if key != 'nodes' and tree[key] != copy[name].get(key)}
            nodes = [key for key in set(tree['nodes']) | set(copy[name]['nodes'])
                     if tree['nodes'].get(key) != copy[name]['nodes'].get(key)]
            if fields or nodes:
                return name, fields, len(nodes), [(copy[name]['nodes'].get(key), tree['nodes'].get(key)) for key in nodes[:1]]
        return None

    def run(partial, nap, seed, directory):
        directory.mkdir()
        client = Process(app_command(out, partial), environment(directory / 'runtime', out), directory, 'GUEST_AX_EVENT ')
        try:
            client.wait('ready')
            assert client.command({'op': 'navigate', 'url': f'{base}/changes.html?seed={seed}&depth=2'})['ok']
            client.wait('title', lambda v: v['title'] == 'AX_CHANGES_READY')
            assert client.command({'op': 'nap', 'ms': nap})['ok']
            start = len(client.events)
            for number in range(1, rounds + 1):
                assert client.action(client.node('Next round')[0])['outcome'] == 'accepted'
                client.node(f'Round {number}')
                client.settled(0.8 + nap / 1000)
                copy = in_order(client.trees.values())
                before = len(client.events)
                assert client.command({'op': 'resume'})['ok']  # Brings a snapshot, and does not ask the page.
                snapshot = client.wait('update', after=before)
                assert snapshot['snapshot'], 'something changed after all'
                wrong = difference(copy, in_order(snapshot['trees']))
                assert not wrong, (f'seed {seed}, round {number}', wrong)
            updates = [event for event in client.events[start:] if event['event'] == 'update' and not event['snapshot']]
            trees = [tree for update in updates for tree in update['sent']]
            assert all(('partial' in tree) == ('moved' in tree) == ('removed_nodes' in tree) for tree in trees)
            numbers = {'deltas': len(updates), 'joined': sum('coalesced_updates' in update for update in updates),
                       'trees': len(trees), 'partial': sum('partial' in tree for tree in trees),
                       'elements': sum(len(tree['nodes']) for update in updates for tree in update['trees']),
                       'sent': sum(len(tree['nodes']) for tree in trees),
                       'moved': sum(len(tree.get('moved', [])) // 5 for tree in trees),
                       'removed': sum(len(tree.get('removed_nodes', [])) for tree in trees),
                       'most frames': max(len(update['trees']) for update in client.events if update['event'] == 'update')}
            if partial:
                assert numbers['partial'] and numbers['sent'] * 2 < numbers['elements'], numbers
                assert numbers['joined'] or not nap, numbers
            else:
                assert not numbers['partial'] and not numbers['joined'], numbers
            client.close()
            return numbers
        finally:
            client.dispose()

    for name, partial, nap, seed in (('changes', True, 0, 1), ('changes-slow', True, 400, 2),
                                     ('whole', False, 0, 3), ('whole-slow', False, 400, 4)):
        try:
            results[name] = run(partial, nap, seed, evidence / name)
        except AssertionError as error:
            failures[name] = str(error)[:1500]
        print('PARTIAL', name, failures.get(name, results.get(name)), flush=True)
    assert not failures, failures
    return results


def processor_seconds(pids):
    """The time that these processes have used so far, in user mode and in the kernel."""
    ticks = 0
    for pid in pids:
        fields = (Path('/proc') / str(pid) / 'stat').read_text().rsplit(')', 1)[1].split()
        ticks += int(fields[11]) + int(fields[12])
    return ticks / os.sysconf('SC_CLK_TCK')


def busy_frames(out, evidence, base, server):
    """An update carries the trees that changed, and those in a frame that moved. The other numbers are only reported."""
    evidence.mkdir()
    client = Process(app_command(out),
                     environment(evidence / 'runtime', out), evidence, 'GUEST_AX_EVENT ')
    processes = None
    try:
        client.wait('ready')
        assert client.command({'op': 'navigate', 'url': base + '/busy.html'})['ok']
        client.wait('load', lambda v: v['status'] == 200)
        names = [f'Busy {i} text 0' for i in range(1, 31)] + ['Moving text 0', 'Inner text 0']
        for name in names:
            client.node(name)
        # A frame has no place before the page around it names it. Until then the page still builds itself.
        client.wait('update', lambda _: all(client.named(name)[1]['bounds_available'] for name in names))
        known = {name: client.node(name)[0]['tree'] for name in ('Move frame', 'Moving text 0', 'Inner text 0')}
        frames = len(client.trees)
        processes = OwnedProcesses(client.child.pid, out)
        browser = [row['pid'] for row in processes.members if row['role'] == 'browser']
        assert browser, processes.members

        assert client.command({'op': 'summarize', 'on': True})['ok']
        before = len(client.events)
        guest, app = processor_seconds(browser), processor_seconds([client.child.pid])
        assert client.action(client.node('Change texts')[0])['outcome'] == 'accepted'
        wait_receipt(server, '/order', client, {'step': ['texts']})
        assert client.command({'op': 'summarize', 'on': False})['ok']
        assert client.command({'op': 'resync'})['ok']
        for i in range(1, 31):
            client.node(f'Busy {i} text 40')
        guest, app = processor_seconds(browser) - guest, processor_seconds([client.child.pid]) - app
        updates = [value for value in client.events[before:] if value['event'] == 'update-summary']
        single = [value for value in updates if value['coalesced_updates'] == '0']
        numbers = {'frames': frames, 'page_changes': 30 * 40, 'updates': len(updates),
                   'not_coalesced': len(single),
                   'trees': sum(len(value['trees']) for value in updates),
                   'most_trees_in_one_not_coalesced': max((len(value['trees']) for value in single), default=0),
                   'bytes': sum(value['bytes'] for value in updates),
                   'guest_browser_seconds': round(guest, 2), 'app_seconds': round(app, 2)}
        (evidence / 'numbers.json').write_text(json.dumps(numbers, indent=2) + '\n')
        print('BUSY_FRAMES', json.dumps(numbers), flush=True)
        # One update has all frames that changed since the last one, but none that did not. The click gives the button
        # the focus, so the page itself comes at the beginning.
        still = {known['Moving text 0'], known['Inner text 0']}
        assert single and not any(value['snapshot'] or set(value['trees']) & still for value in single) and \
            not any(known['Move frame'] in value['trees'] for value in single[3:]), (
                'a changed text sent other trees along', numbers)
        assert numbers['trees'] <= numbers['page_changes'], ('trees were sent without a change', numbers)

        client.settled()  # Every frame also answers the Resync() from above.
        moved = []
        start = {name: client.node(name)[1]['bounds'][0] for name in ('Moving text 0', 'Inner text 0')}
        for move in range(1, 6):
            before = len(client.events)
            assert client.action(client.node('Move frame')[0])['outcome'] == 'accepted'
            client.wait('update', lambda _: all(client.named(name)[1]['bounds'][0] == left + 50 * move
                                                for name, left in start.items()), after=before)
            moved += [value for value in client.events[before:] if value['event'] == 'update' and
                      'coalesced_updates' not in value and not value['snapshot']]
        others = [set(tree['id'] for tree in value['trees']) - set(known.values()) for value in moved]
        assert moved and not any(others), ('a moved frame sent others along', len(moved), others)
        client.close()
        return numbers
    finally:
        client.dispose()
        if processes is not None:
            processes.close()


SELECT_ALL, COPY, PASTE = 117, 113, 114  # CEF MENU_ID constants


class OrderPage:
    """A page that reports what it saw, and the ways to act on it without waiting."""

    def __init__(self, out, evidence, base, server):
        evidence.mkdir()
        self.server, self.held = server, {}
        for event in (server.page_held, server.page_release, server.hold_page, server.frame_release):
            event.clear()
        with server.lock:
            server.receipts.clear()
        self.client = Process(app_command(out),
                              environment(evidence / 'runtime', out), evidence, 'GUEST_AX_EVENT ')
        self.client.wait('ready')
        assert self.client.command({'op': 'start-edits'})['ok']
        self.load(base + '/order.html')

    def load(self, url):
        before = len(self.client.events)
        assert self.client.command({'op': 'navigate', 'url': url})['ok']
        loaded = self.client.wait('load', lambda v: v['status'] == 200, after=before)
        self.client.wait('update', lambda v: v['document'] == loaded['document'] and self.client.named('Press'), after=before)
        self.nodes = {name: self.client.node(name)[0] for name in
                      ('First field', 'Second field', 'Press', 'Hold page', 'Add frame', 'List')}

    def send(self, op, **details):
        queued = self.client.command(dict(op=op, document=self.nodes['Press']['document'],
                                          geometry=self.nodes['Press']['geometry'], **details))
        assert queued['ok'], queued
        return queued['id']

    def element(self, name, action='default'):
        return self.send('action', **{k: v for k, v in self.nodes[name].items() if k not in ('document', 'geometry')},
                         action=action, source='agent', value='', anchor=0, focus=0, capture_us='1')

    def outcome(self, action):
        receipt = self.client.wait('interaction', lambda v: v['id'] == action)
        assert int(receipt['dispatch_us']) > self.held.get(action, 0), ('left while it had to wait', receipt, self.held)
        return receipt['outcome']

    def unanswered(self, action):
        """The guest has handled a later call and still holds the action back.

        Its receipt can come on another way than the answer to that call. So the guest's own clock decides, too."""
        before = len(self.client.events)
        assert self.client.command({'op': 'resync'})['ok']
        answer = self.client.wait('update', lambda v: v['snapshot'], after=before)
        assert not any(v['event'] == 'interaction' and v['id'] == action for v in self.client.events), action
        self.held[action] = int(answer['capture_us'])

    def saw(self, step, **data):
        wait_receipt(self.server, '/order', self.client, {k: [v] for k, v in dict(data, step=step).items()})

    def dispose(self):
        for event in (self.server.page_release, self.server.hold_page, self.server.frame_release):
            event.set()
        self.client.dispose()


@contextmanager
def busy_machine():
    """Two busy loops for every processor."""
    loops = []
    try:
        for _ in range(2 * os.cpu_count()):
            loops.append(subprocess.Popen(['sh', '-c', 'while :; do :; done']))
        yield
    finally:
        for loop in loops:
            loop.kill()
            loop.wait()


def order_waits(out, evidence, base, server):
    """An action on another way stays with the guest while the page has not handled the one before."""
    page = OrderPage(out, evidence, base, server)
    try:
        assert page.outcome(page.element('First field', 'focus')) == 'accepted'
        page.saw('focus')
        server.hold_page.set()
        assert server.page_held.wait(60), 'the page did not ask to be held'
        text, press = page.send('text', text='one'), page.element('Press')
        assert page.outcome(text) == 'accepted'
        page.unanswered(press)
        server.page_release.set()
        assert page.outcome(press) == 'accepted'
        page.saw('press', first='one', second='old', wheel='0')
        page.client.close(endpoints=3)
    finally:
        page.dispose()


def order_restart(out, evidence, base, server):
    """A frame navigates and describes itself again. That is no sign that the page has performed an action."""
    page = OrderPage(out, evidence, base, server)
    try:
        assert page.outcome(page.element('First field', 'focus')) == 'accepted'
        page.saw('focus')
        assert page.outcome(page.element('Add frame')) == 'accepted'
        page.saw('frame')
        held, text = page.element('Hold page'), page.send('text', text='one')
        assert page.outcome(held) == 'accepted'
        assert server.page_held.wait(60), 'the page did not ask to be held'
        page.unanswered(text)
        server.frame_release.set()
        page.saw('later')  # The frame has a renderer of its own, so it loads while this page is held.
        page.unanswered(text)
        assert page.nodes['Press']['tree'] in page.client.trees, 'the page went although only its frame navigated'
        server.page_release.set()
        assert page.outcome(text) == 'accepted'
        page.client.wait('update', lambda _: (page.client.named('First field') or [0, {'value': ''}])[1]['value'] == 'one')
        page.client.node('Later button')
        page.client.close(endpoints=3)
    finally:
        page.dispose()


def order_paste(out, evidence, base, server):
    """A page that pastes waits for the app. The app's answer is no action, so nothing holds it back."""
    page = OrderPage(out, evidence, base, server)
    try:
        assert page.outcome(page.element('First field', 'focus')) == 'accepted'
        paste, text, press = page.send('edit', command=PASTE), page.send('text', text=' two'), page.element('Press')
        page.client.wait('read-held')
        page.unanswered(text)
        assert page.client.command({'op': 'release-read', 'text': 'one'})['ok']
        assert [page.outcome(action) for action in (paste, text, press)] == ['accepted'] * 3
        page.saw('press', first='one two', second='old', wheel='0')
        page.client.close(endpoints=3)
    finally:
        page.dispose()


def order_wheel(out, evidence, base, server, rounds=100):
    """Wheel events leave the browser one by one. An element action follows the last one."""
    page = OrderPage(out, evidence, base, server)
    try:
        with busy_machine():
            for count in range(1, rounds + 1):
                actions = [*(page.send('wheel', x=340, y=40, delta=-120) for _ in range(3)), page.element('Press')]
                assert [page.outcome(action) for action in actions] == ['accepted'] * len(actions), count
                page.saw('press', second='old', wheel=str(360 * count))
        page.client.close(endpoints=3)
        return {'rounds': rounds}
    finally:
        page.dispose()


def order_wheel_navigation(out, evidence, base, server, rounds=5):
    """Half a second after its last wheel event the page before ends its scrolling. The new page goes on with its own."""
    page = OrderPage(out, evidence, base, server)
    try:
        for count in range(1, rounds + 1):
            assert page.outcome(page.send('wheel', x=340, y=40, delta=-120)) == 'accepted'
            with server.lock:
                server.receipts.clear()
            page.load(f'{base}/order.html?{count}')
            for _ in range(20):  # Closer together than half a second, so this is one scrolling.
                assert page.outcome(page.send('wheel', x=340, y=40, delta=-120)) == 'accepted'
                time.sleep(0.05)
            assert page.outcome(page.element('Press')) == 'accepted'
            page.saw('press', second='old', wheel=str(120 * 20))
        page.client.close(endpoints=3)
        return {'rounds': rounds}
    finally:
        page.dispose()


def order_list(out, evidence, base, server):
    """An open drop-down list has a widget of its own. Actions still follow input to it."""
    page = OrderPage(out, evidence, base, server)
    try:
        before = len(page.client.events)
        page.element('List')
        shown = page.client.wait('popup', lambda v: v['visible'] and v['width'] > 0, after=before)
        page.client.wait('update', lambda v: v['geometry'] == shown['geometry'] and page.client.named('Press'), after=before)
        page.nodes['Press'], _ = page.client.node('Press')
        moved, press = page.send('pointer', surface=1, x=10, y=10, action='move'), page.element('Press')
        assert [page.outcome(moved), page.outcome(press)] == ['accepted'] * 2
        page.saw('press', second='old', wheel='0')
        page.client.close(endpoints=3)
    finally:
        page.dispose()


def order_sequences(out, evidence, base, server, rounds=40):
    """The sequences that T1000 reported, sent without waiting on a busy machine."""
    page = OrderPage(out, evidence, base, server)
    try:
        with busy_machine():
            for count in range(rounds):
                if count:
                    with server.lock:
                        server.receipts.clear()
                    page.load(f'{base}/order.html?{count}')
                actions = [page.element('First field'), page.send('text', text='one'),
                           page.element('Second field', 'focus'),
                           page.send('key', key=65, native=38, modifiers=4), page.send('key', key=65, native=38, modifiers=4, up=True),
                           page.send('text', text='new'),
                           page.element('Press'),
                           page.send('pointer', x=40, y=280, action='down'), page.send('pointer', x=40, y=280, action='up'),
                           page.send('edit', command=SELECT_ALL), page.send('edit', command=COPY)]
                assert [page.outcome(action) for action in actions] == ['accepted'] * len(actions), count
                page.saw('press', first='one', second='new', wheel='0')
                page.saw('copy', selected='true')
        page.client.close(endpoints=3)
        return {'rounds': rounds}
    finally:
        page.dispose()


class PrivateBus:
    def __init__(self, root, env):
        root.mkdir()
        self.address = 'unix:path=' + str(root / 'bus')
        self.log = (root / 'services.log').open('xb')
        self.daemon = subprocess.Popen(['dbus-daemon', '--session', '--nofork', '--nopidfile',
            '--address=' + self.address, '--print-address=1'], env=env,
            stdout=subprocess.PIPE, stderr=self.log)
        assert self.daemon.stdout.readline().strip().startswith(b'unix:'), 'private bus failed'
        self.env = dict(env, AT_SPI_BUS_ADDRESS=self.address, DBUS_SESSION_BUS_ADDRESS=self.address,
                        NO_AT_BRIDGE='0', PYTHONPATH=str(REPO / 'tools'))
        self.registry = subprocess.Popen(['/usr/libexec/at-spi2-registryd'], env=self.env,
                                          stdout=self.log, stderr=subprocess.STDOUT)
        # Popen is not service readiness. Embed may otherwise race the registry's
        # acquisition of its well-known name on this private, non-activating bus.
        import dbus
        connection = dbus.bus.BusConnection(self.address)
        deadline = time.monotonic() + 60
        try:
            while not connection.name_has_owner('org.a11y.atspi.Registry'):
                assert self.registry.poll() is None, 'private AT-SPI registry exited before readiness'
                assert time.monotonic() < deadline, 'private AT-SPI registry did not become ready'
                time.sleep(0.02)
        except BaseException:
            self.close()
            raise
        finally:
            connection.close()

    def close(self):
        cleanup_steps(lambda: stop_process(self.registry), lambda: stop_process(self.daemon), self.log.close)


def orca(out, evidence, base, server):
    evidence.mkdir()
    env = environment(evidence / 'runtime', out)
    display = PrivateDisplay(evidence / 'display-service', env)
    bus = None
    client = reader = None
    sink = evidence / 'speech.jsonl'
    try:
        bus = PrivateBus(evidence / 'bus-service', display.env)
        client = Process(['/usr/bin/python3', str(SUPPORT / 'bridge.py'), '--bus', bus.address,
                          '--out', str(out)], bus.env, evidence, 'GUEST_AX_EVENT ')
        client.wait('bridge-ready')
        client.wait('ready')
        assert client.command({'op': 'navigate', 'url': base + '/index.html'})['ok']
        client.node('Frame Action')
        client.node('Nested Action')
        client.wait('load', lambda v: v['status'] == 200)
        initial, _ = client.node('Native Action')
        before = len(client.events)
        assert client.command(dict(initial, op='focus'))['ok']
        client.wait('update', lambda v: v['view_focused'], after=before)
        assert client.command({'op': 'drop-next-delta'})['ok']
        text, _ = client.node('Native text')
        assert client.action(text, 'focus')['outcome'] == 'accepted'
        dropped = client.wait('bridge-update-dropped')
        assert client.action(text, 'set-value', value='Gap recovery 中文😀')['outcome'] == 'accepted'
        # A full producer snapshot already is a resynchronization barrier; a
        # later delta must instead cause the bridge to request that snapshot.
        # The adapter unit separately proves the actual gap -> Resync call.
        recovered = client.wait('bridge-applied', lambda v: v['snapshot'] and
                                int(v['sequence']) > int(dropped['sequence']))
        requested = next((v for v in client.events if v['event'] == 'bridge-resync' and
                          int(v['observed_sequence']) > int(dropped['sequence'])), None)
        value_update = client.wait('update', lambda v: any(
            node['name'] == 'Native text' and node['value'] == 'Gap recovery 中文😀'
            for tree in v['trees'] for node in tree['nodes']))
        app_value = client.wait('bridge-applied', lambda v: int(v['sequence']) >= int(value_update['sequence']))
        before = len(client.events)
        assert client.command({'op': 'configure', 'width': 800, 'height': 600, 'scale': 1.5})['ok']
        scaled = client.wait('configured', lambda v: v['scale'] == 1.5, after=before)
        client.wait('update', lambda v: v['geometry'] == scaled['geometry'] and
                    client.named('Native Action') is not None and
                    client.named('Native Action')[1]['bounds_available'], after=before)
        reader_dir = evidence / 'orca'
        reader_dir.mkdir()
        reader = Process(['/usr/bin/python3', str(SUPPORT / 'orca_consumer.py')],
                         dict(bus.env, ALLOY_AX_SPEECH_SINK=str(sink)), reader_dir, 'GUEST_ORCA_EVENT ')
        reader.peers = [client]
        reader.wait('ready')
        found = reader.command({'op': 'find', 'name': 'Native Action'}, 'found')
        assert found['focus_queued'], found
        client.wait('atspi-focus', lambda v: v['name'] == 'Native Action')
        bounds = reader.command({'op': 'bounds'}, 'bounds')
        assert bounds['window'] == [60, 120, 270, 60] and bounds['screen'] == [100, 180, 270, 60], bounds
        assert reader.command({'op': 'activate'}, 'invoked')['queued']
        client.wait('title', lambda v: v['title'] == 'AX_INVOKED')
        interaction = client.wait('interaction', lambda v: v['source'] == 'screen-reader' and
                                  v['kind'] == 'ax' and v['action'] == 'default' and v['outcome'] == 'accepted')
        wait_receipt(server, '/clicked', client)
        entry = reader.command({'op': 'find', 'name': 'Native text'}, 'found')
        assert entry['focus_queued'], entry
        reader.command({'op': 'read'}, 'read')
        cross_frame = reader.command({'op': 'find', 'name': 'Frame Action'}, 'found')
        assert cross_frame['focus_queued'], cross_frame
        client.wait('atspi-focus', lambda v: v['name'] == 'Frame Action')
        frame_bounds = reader.command({'op': 'bounds'}, 'bounds')
        assert frame_bounds['window'] == [75, 450, 300, 60] and frame_bounds['screen'] == [115, 510, 300, 60], frame_bounds
        assert reader.command({'op': 'activate'}, 'invoked')['queued']
        wait_receipt(server, '/frame-clicked', client)
        wait_receipt(server, '/frame-focused', client)
        after = len(client.events)
        returned = reader.command({'op': 'find', 'name': 'Native text'}, 'found')
        assert returned['focus_queued'], returned
        client.wait('atspi-focus', lambda v: v['name'] == 'Native text', after=after)
        current, _ = client.node('Native text')
        after = len(client.events)
        assert client.command(dict(current, op='focus', focused=False))['ok']
        blurred = client.wait('update', lambda v: not v['view_focused'], after=after)
        client.wait('bridge-applied', lambda v: v['sequence'] == blurred['sequence'], after=after)
        blur_state = reader.command({'op': 'state'}, 'state')
        assert not blur_state['focused'], blur_state
        after = len(client.events)
        assert client.command(dict(current, op='focus', focused=True))['ok']
        client.wait('atspi-focus', lambda v: v['name'] == 'Native text', after=after)
        focus_state = reader.command({'op': 'state'}, 'state')
        assert focus_state['focused'], focus_state
        assert client.action(current, 'set-value', value='')['outcome'] == 'accepted'
        empty_update = client.wait('update', lambda v: any(node['name'] == 'Native text' and node['value'] == ''
            for tree in v['trees'] for node in tree['nodes']))
        client.wait('bridge-applied', lambda v: int(v['sequence']) >= int(empty_update['sequence']))
        empty_text = reader.command({'op': 'text'}, 'text')
        assert empty_text['text'] == '' and empty_text['characters'] == 0, empty_text
        reader.send({'op': 'quit'})
        assert reader.child.wait(timeout=60) == 0
        spoken = [json.loads(line) for line in sink.read_text().splitlines()]
        assert any('Native Action' in value['text'] for value in spoken), spoken
        assert any('Frame Action' in value['text'] for value in spoken), spoken
        assert any('Gap recovery' in value['text'] for value in spoken), spoken
        client.close()
        return {'native_action': interaction, 'cross_frame': cross_frame, 'spoken': spoken,
                'dropped_delta': dropped, 'resync': requested, 'recovered': recovered, 'app_value': app_value,
                'bounds': bounds, 'frame_bounds': frame_bounds, 'blur_state': blur_state, 'focus_state': focus_state,
                'empty_text': empty_text,
                'consumer': 'installed unmodified Orca core, real AT-SPI, app speech-server plugin',
                'keyboard_device_path': 'not part of windowless connector proof'}
    finally:
        cleanup_steps(*([reader.dispose] if reader else []),
                      *([client.dispose] if client else []),
                      *([bus.close] if bus else []), display.close)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--check', choices=('tree-actions', 'all'), default='all')
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--case', choices=('native', 'scroll-visible', 'many-frames', 'one-frame', 'loading-page',
                                           'updates-while-loading', 'ended-loads', 'resync', 'paused-updates', 'partial-trees', 'busy-frames', 'starts', 'popup-starts',
                                           'order-waits', 'order-restart', 'order-paste', 'order-list', 'order-wheel',
                                           'order-wheel-navigation', 'order-sequences'),
                        help='run one part of tree-actions alone')
    parser.add_argument('--partial-trees', action='store_true', help='with an app that takes partial trees')
    args = parser.parse_args()
    global PARTIAL_TREES
    PARTIAL_TREES = args.partial_trees
    out = args.out.resolve()
    validate_output(WORK, out)
    evidence = args.evidence.resolve()
    evidence.mkdir(parents=True, exist_ok=False)
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0),
        partial(Fixture, directory=str(REPO / 'tools/testdata/guest-accessibility')))
    server.lock, server.receipts = threading.Lock(), []
    server.page_held, server.page_release = threading.Event(), threading.Event()
    server.hold_page, server.frame_release = threading.Event(), threading.Event()
    server.picture_release = threading.Event()
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    base = f'http://127.0.0.1:{server.server_port}'
    cases = {
        'native': lambda: native(out, evidence / 'native', base, server),
        'scroll-visible': lambda: scroll_visible(out, evidence / 'scroll-visible', base, server),
        'many-frames': lambda: many_frames(out, evidence / 'many-frames', base, server),
        'one-frame': lambda: one_frame(out, evidence / 'one-frame', base),
        'loading-page': lambda: loading_page(out, evidence / 'loading-page', base, server),
        'updates-while-loading': lambda: updates_while_loading(out, evidence / 'updates-while-loading', base, server),
        'ended-loads': lambda: ended_loads(out, evidence / 'ended-loads', base, server),
        'paused-updates': lambda: paused_updates(out, evidence / 'paused-updates', base, server),
        'partial-trees': lambda: partial_trees(out, evidence / 'partial-trees', base, server),
        'resync': lambda: resync(out, evidence / 'resync', base, server),
        'busy-frames': lambda: busy_frames(out, evidence / 'busy-frames', base, server),
        'starts': lambda: starts(out, evidence / 'starts', base + '/replacement.html',
                                 [('app', 'Replacement Action')]),
        # A popup goes from its blank document to its page while the app starts its endpoints.
        'popup-starts': lambda: [starts(out, evidence / f'popup-starts-{round}', base + '/opener.html',
                                        [('app', 'Open popup'), ('popup', 'Replacement Action')])
                                 for round in range(5)],
        'order-waits': lambda: order_waits(out, evidence / 'order-waits', base, server),
        'order-restart': lambda: order_restart(out, evidence / 'order-restart', base, server),
        'order-paste': lambda: order_paste(out, evidence / 'order-paste', base, server),
        'order-list': lambda: order_list(out, evidence / 'order-list', base, server),
        'order-wheel': lambda: order_wheel(out, evidence / 'order-wheel', base, server),
        'order-wheel-navigation': lambda: order_wheel_navigation(out, evidence / 'order-wheel-navigation', base, server),
        'order-sequences': lambda: order_sequences(out, evidence / 'order-sequences', base, server),
    }
    try:
        results = {name: run() for name, run in cases.items() if args.case in (None, name)}
        print('GUEST_AX_PASS', flush=True)
        if args.check == 'all':
            with server.lock:
                server.receipts.clear()
            results['orca'] = orca(out, evidence / 'orca', base, server)
            print('GUEST_ORCA_PASS', flush=True)
        results['protected_acceptance'] = 'pending M2 merge; explicit developmental protection used'
        (evidence / 'results.json').write_text(json.dumps(results, ensure_ascii=True, indent=2) + '\n')
    finally:
        server.picture_release.set()
        server.shutdown()
        server.server_close()
        thread.join(timeout=30)
    return 0


if __name__ == '__main__':
    sys.exit(main())
