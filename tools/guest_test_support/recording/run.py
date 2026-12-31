#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Drive one windowless T1000 view and export its app-owned overlay."""
import argparse
from contextlib import contextmanager
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import sys
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from guest_test_support.media.client import Client
from guest_test_support.recording.verify_overlay import MARKER, SCHEMA, gap_time_us, verify
from workspace import validate_output, workspace_path

FIXTURE = Path(__file__).resolve().parent
START_AUDIO = (65, 26)
EDITOR = (80, 70)
SCROLLER = (80, 190)
GAP_PACKETS = 8
SELECT_ALL = 117  # CEF MENU_ID_SELECT_ALL, independent of the localized label.


class Handler(SimpleHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        if self.path == '/page.html':
            super().do_GET()
        else:
            self.send_error(404)


@contextmanager
def serve_page():
    with ThreadingHTTPServer(('127.0.0.1', 0), partial(Handler, directory=FIXTURE)) as server:
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            yield f'http://127.0.0.1:{server.server_port}/page.html'
        finally:
            server.shutdown()
            thread.join()


def shows_marker(number):
    """Whether the recorder's receipt is of a picture with the page's marker.

    Bit i of its number is the pixel at (8 * i + 4) / 3 in the marker's row."""
    cells = {(8 * index + 4) // 3 // 4: number >> index & 1 for index in range(24)}
    return sum(cells[bit] << bit for bit in range(8)) == MARKER


def app_time():
    return time.monotonic_ns() // 1000


class Scenario:
    def __init__(self, client):
        self.client = client
        self.attempts = []

    def send(self, kind, **fields):
        queued = self.client.command('overlay ' + json.dumps(dict(kind=kind, **fields)), 'overlay-queued')
        if not queued['ok'] or queued['kind'] != kind:
            raise ValueError(f'{kind} was not queued: {queued}')
        return queued

    def action(self, kind, *, point=None, expect='accepted', details=None, menu=None, **fields):
        cursor = len(self.client.events)
        queued = self.send(kind, **fields)
        receipt = self.client.wait('interaction', lambda row:
            row['capture_us'] == queued['capture_us'] and row['kind'] == kind, after=cursor)
        if queued['id'] and queued['id'] != receipt['id']:
            raise ValueError(f'{kind} receipt ID differs from submitted ID: {receipt}')
        if receipt['outcome'] != expect:
            raise ValueError(f'{kind} dispatch produced {receipt["outcome"]!r}, expected {expect!r}.')
        attempt = {key: queued[key] for key in ('view', 'document', 'generation', 'capture_us')}
        attempt.update(id=queued['id'] or receipt['id'], kind=kind, outcome=expect,
                       source='app', surface=fields.get('surface', 0), point=point, details=details or {})
        if menu is not None:
            attempt['menu'] = menu
        self.attempts.append(attempt)
        return attempt

    def pointer(self, action, point, button=0, surface=0, expect='accepted'):
        return self.action('pointer', point=list(point), x=point[0], y=point[1], action=action,
                           button=button, surface=surface, expect=expect,
                           details=dict(action=action, button=button))

    def settle(self, attempt, stage, x, y, value):
        self.client.wait('title', lambda row: row['title'] == f'settled:{stage}')
        attempt.update(effect=[stage, x, y, value], limit_us=app_time())

    def unchanged(self, attempt):
        cursor = len(self.client.events)
        # Use recorder admission, which owns the mux picture clock. The
        # compositor reference can be later than actual frame arrival.
        picture = self.client.wait('recorded-picture', lambda row:
            row['ready_app_us'] > attempt['capture_us'] + 1_000, after=cursor)
        attempt.update(effect=None, limit_us=max(app_time(), picture['ready_app_us'] + 1_001))

    def menu(self, stage):
        cursor = len(self.client.events)
        down = self.pointer('down', EDITOR, button=2)
        self.pointer('up', EDITOR, button=2)
        menu = self.client.wait('overlay-menu', after=cursor)
        if (menu['x'], menu['y']) != EDITOR:
            raise ValueError(f'Native menu coordinates do not match the editor: {menu}')
        self.settle(down, stage, *EDITOR, 2)
        return menu

    def ax_target(self):
        cursor = 0
        trees = {}
        while True:
            event = self.client.wait('overlay-ax', after=cursor)
            cursor = self.client.events.index(event, cursor) + 1
            update = event['update']
            if update['snapshot']:
                trees.clear()
            for removed in update.get('removed', []):
                trees.pop(removed, None)
            for tree in update['trees']:
                trees[tree['id']] = tree
            for tree in trees.values():
                for node in tree['nodes']:
                    if (node['role'] == 'button' and node['name'] == 'Recording AX target'
                            and not node['ignored']):
                        return dict(tree=tree['id'], tree_generation=str(tree['generation']),
                                    node=node['id'], node_generation=str(node['generation']))

    def inject_gap(self):
        cursor = len(self.client.events)
        self.send('gap', packets=GAP_PACKETS)
        first = self.client.wait('overlay-audio-gap', after=cursor)
        last = first['sequence'] + GAP_PACKETS - 1
        self.client.wait('overlay-audio-gap', lambda row: row['sequence'] == last, after=cursor)
        self.client.wait('pcm', lambda row: row['sequence'] > last and row['peak'] > 0.1, after=cursor)

    def wait_for_page(self):
        """The page is ready and its marker is in the recording, not only a picture from before its first paint."""
        self.client.wait('title', lambda row: row['title'] == 'ready')
        self.client.wait('recorded-picture', lambda row: shows_marker(row['number']),
                         missing="No recorded picture shows the page's marker: the page stays blank.")

    def exercise(self, url, recording_dir):
        prepared = self.client.wait('prepared')
        if not prepared['media'] or prepared['protection'] != 'data-writes-denied':
            raise ValueError(f'Guest did not prepare protected media: {prepared}')
        self.client.wait('overlay-ready')
        self.client.wait('configured', lambda row: row['width'] == 640 and row['height'] == 480)
        self.client.wait('audio-state', lambda row: row['state'] == 'configured')
        self.client.wait('clock', lambda row: row['generation'] > 0)
        self.client.command(f'record {recording_dir}', 'recording', lambda row: row['ok'])
        self.client.send(f'navigate {url}')
        self.client.wait('load', lambda row: row['status'] == 200)
        self.wait_for_page()
        self.action('focus')
        self.pointer('down', START_AUDIO)
        attempt = self.pointer('up', START_AUDIO)
        self.settle(attempt, 10, *START_AUDIO, 1)
        self.pointer('down', EDITOR)
        attempt = self.pointer('up', EDITOR)
        self.settle(attempt, 1, *EDITOR, 1)
        attempt = self.pointer('down', EDITOR, surface=1, expect='rejected:coordinates')
        self.unchanged(attempt)

        attempt = self.action('key', character=97, details={'character': 97})
        self.settle(attempt, 2, 0, 0, 97)
        attempt = self.action('wheel', point=list(SCROLLER), x=SCROLLER[0], y=SCROLLER[1],
                              dy=-80, details={'delta_y': -80})
        self.settle(attempt, 3, *SCROLLER, 1)
        attempt = self.action('ime-set', text='\u6f22', details={'text': '\u6f22'})
        self.settle(attempt, 4, 0, 0, 0x22)
        attempt = self.action('ime-commit', text='\u5b57', details={'text': '\u5b57'})
        self.settle(attempt, 5, 0, 0, 0x57)
        self.inject_gap()

        menu = self.menu(6)
        attempt = self.action('menu-decision', cancel=True, menu=[menu['request'], -1, *EDITOR])
        self.unchanged(attempt)
        menu = self.menu(7)
        if not any(item['command'] == SELECT_ALL and item['native'] and item['enabled']
                   for item in menu['items']):
            raise ValueError(f'Native Select All command is unavailable: {menu}')
        attempt = self.action('menu-decision', command=SELECT_ALL, menu=[menu['request'], SELECT_ALL, *EDITOR])
        self.settle(attempt, 8, 0, 0, 2)
        target = self.ax_target()
        attempt = self.action('ax', details=dict(action='default', **target), **target)
        self.settle(attempt, 9, 0, 0, 1)


def write_overlay(directory, events):
    recorder = json.loads((directory / 'result.json').read_text())
    origin = min(recorder['video_base_us'], recorder['audio_admission_base_us'])
    clocks = [row for row in events if row['event'] == 'clock' and row['generation']]
    clock = clocks[-1]
    if any(row['generation'] != clock['generation'] for row in clocks):
        raise ValueError('The session clock changed generation during recording.')
    header = dict(type='clock', schema=SCHEMA, origin_app_us=origin, clock='app-monotonic-us',
                  session_offset_us=clock['offset_us'], uncertainty_us=clock['uncertainty_us'],
                  clock_generation=clock['generation'])
    menus = {str(row['request']): [row['x'], row['y']] for row in events if row['event'] == 'overlay-menu'}
    actions = []
    gaps = []
    for event in events:
        fields = {key: value for key, value in event.items() if key not in ('event', 'thread')}
        if event['event'] == 'interaction':
            if event['kind'] == 'menu-decision':
                fields['menu_point'] = menus[event['details']['request']]
            actions.append(dict(fields, type='interaction', time_us=event['capture_us'] - origin,
                                dispatch_time_us=event['dispatch_us'] - clock['offset_us'] - origin
                                if event['dispatch_us'] else None))
        elif event['event'] == 'overlay-audio-gap':
            gaps.append(dict(fields, type='pcm-gap', reason='injected-app-omission',
                             time_us=gap_time_us(event['reference_us'], recorder, origin)))
        elif event['event'] == 'recorder-gap':
            gaps.append(dict(fields, type='recorder-loss'))
        elif event['event'] == 'log-receipt' and event['log_dropped']:
            raise ValueError(f"App receipt sink lost {event['log_dropped']} rows.")
    with (directory / 'overlay.jsonl').open('x') as stream:
        for row in [header, *sorted(actions, key=lambda action: action['id']), *gaps]:
            stream.write(json.dumps(row, ensure_ascii=True) + '\n')


def run(out, evidence):
    recording_dir = evidence / 'app'
    attempts_path = evidence / 'attempts.json'
    with serve_page() as url:
        client = Client(out, evidence, playback=True, arguments=('--acceptance-overlay',))
        try:
            scenario = Scenario(client)
            scenario.exercise(url, recording_dir)
            client.finish()
            attempts_path.write_text(json.dumps(dict(interactions=scenario.attempts,
                                                    gap_packets=GAP_PACKETS), indent=2) + '\n')
            write_overlay(recording_dir, client.events)
        finally:
            client.dispose()
    return verify(recording_dir, attempts_path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--evidence', type=Path, required=True)
    args = parser.parse_args()
    repo = FIXTURE.parents[2]
    work = workspace_path(repo)
    out = args.out.resolve()
    validate_output(work, out, repo)
    evidence = args.evidence.resolve()
    if not evidence.is_relative_to(work / 'evidence'):
        parser.error(f'evidence must be under {work / "evidence"}')
    evidence.mkdir(parents=True)
    result = run(out, evidence)
    (evidence / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print('GUEST_T1000_OVERLAY_PASS', json.dumps(result), flush=True)


if __name__ == '__main__':
    main()
