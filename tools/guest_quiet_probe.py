#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""A guest that nobody uses sleeps, and answers at once when somebody does."""
import argparse
from contextlib import contextmanager
import http.server
import json
import os
from pathlib import Path
import select
import subprocess
import threading
import time

from guest_test_support.display import environment
from guest_test_support.native_consumer import native_consumer_executable
from guest_test_support.sdk_compile import compile_consumer
from guest_test_support.session import descendants, process_role, process_threads

SOURCE = Path(__file__).resolve().parent / 'guest_test_support/guest_quiet_probe.cc'
OPERATIONS = ('paint', 'go', 'download', 'dialog')
# The host's turns were about 1000 a second. What is left are Chromium's own
# timers, far less than one of its loops that polls.
MOST_WAKES_A_SECOND = 20
# A loop that never sleeps hardly wakes either, but it takes the whole core.
MOST_CPU_PERCENT = 5
AUDIO_SERVICE = 'audio.mojom.AudioService'

SCRIPT = '''
let count = 0, red = false, tone;
const row = (name, act) => document.getElementById(name).onclick = act;
row('paint', () => paint.style.background = (red = !red) ? '#c03020' : '#2030c0');
row('dialog', () => { confirm('Go on?'); document.title = 'answered ' + ++count; });
row('sound', () => {
  if (tone) { tone.close(); tone = null; }
  else {
    tone = new AudioContext();
    const wave = tone.createOscillator();
    wave.connect(tone.destination); wave.start();
  }
  document.title = (tone ? 'playing ' : 'silent ') + ++count;
});
'''
ROWS = ''.join(
    f'<{tag} id={name} style="position:fixed;left:0;width:100%;height:80px;top:{top}px;background:{color}"{more}>'
    f'{name}</{tag}>' for name, tag, top, color, more in (
        ('paint', 'div', 10, '#2030c0', ''), ('download', 'a', 110, '#ddd', ' href="/file" download'),
        ('dialog', 'div', 210, '#bbb', ''), ('sound', 'div', 310, '#999', '')))


def page(size):
    text = ''.join(f'<p>Paragraph {i} with <a href="#{i}">a link {i}</a>, <b>bold</b> and <i>more</i>.</p>'
                   for i in range(1500 if size == 'large' else 1))
    return f'<!doctype html><title>page</title>{ROWS}<div style="margin-top:420px">{text}</div><script>{SCRIPT}</script>'


class Pages(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def do_GET(self):
        name = self.path.split('?')[0].strip('/')
        body = b'x' * 4096 if name == 'file' else page(name).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'application/octet-stream' if name == 'file' else 'text/html')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_):
        pass


@contextmanager
def pages():
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Pages)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        yield f'http://127.0.0.1:{server.server_address[1]}'
    finally:
        server.shutdown()
        server.server_close()


class App:
    def __init__(self, binary, out, evidence):
        self.log = (evidence / 'app.log').open('x')
        self.process = subprocess.Popen([binary], cwd=out, env=environment(evidence / 'runtime', out),
                                        stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, bufsize=0)
        self.unread = b''
        self.last = {}

    def event(self):
        while b'\n' not in self.unread:
            # The app itself gives up after 20 seconds without an answer.
            assert select.select([self.process.stdout], [], [], 60)[0], 'the app is stuck'
            data = os.read(self.process.stdout.fileno(), 65536)
            assert data, f'the app ended with {self.process.wait()}'
            self.unread += data
        line, self.unread = self.unread.split(b'\n', 1)
        line = line.decode(errors='replace')
        print(line, file=self.log, flush=True)
        return json.loads(line.split(' ', 1)[1]) if line.startswith('QUIET_EVENT ') else None

    def ask(self, command, guest=0, url=''):
        """The microseconds until the answer, negative when there was none."""
        self.process.stdin.write((f'{command} {guest} {url}'.strip() + '\n').encode())
        while True:
            event = self.event()
            if event:
                assert event['event'] != 'unavailable', event
                self.last[event['event']] = event
                if event['event'] == 'done':
                    return event['us']

    def must(self, command, guest=0, url=''):
        taken = self.ask(command, guest, url)
        assert taken >= 0, f'{command} of guest {guest} got no answer'
        return taken

    def finish(self):
        self.process.stdin.close()
        while not (event := self.event()) or event['event'] != 'finished':
            pass
        assert event['clean'] and self.process.wait(30) == 0, event
        self.log.close()


def threads(root):
    """Each thread below the app: what it is, how often it has slept, how long it ran."""
    found = {}
    for pid in [root, *descendants(root)]:
        proc = Path('/proc') / str(pid)
        try:
            arguments = (proc / 'cmdline').read_bytes().split(b'\0')
            role = 'app' if pid == root else process_role(
                arguments, str((proc / 'exe').resolve(strict=True)), lambda: process_threads(proc))
            if AUDIO_SERVICE.encode() in b' '.join(arguments):
                role = 'audio-service'
            for task in (proc / 'task').iterdir():
                status = dict(line.split(':\t', 1) for line in (task / 'status').read_text().splitlines()
                              if ':\t' in line)
                found[pid, int(task.name)] = (
                    role, 'main' if pid == int(task.name) else status['Name'],
                    int(status['voluntary_ctxt_switches']) + int(status['nonvoluntary_ctxt_switches']),
                    int((task / 'schedstat').read_text().split()[0]))
        except (FileNotFoundError, ProcessLookupError):
            continue
    return found


def watch(root, seconds):
    """Wake-ups a second and percent of a core, by thread and by process."""
    before, begin = threads(root), time.monotonic()
    time.sleep(seconds)
    after, taken = threads(root), time.monotonic() - begin
    rows, processes = [], {}
    for key, (role, name, wakes, ran) in after.items():
        _, _, wakes_before, ran_before = before.get(key, (role, name, 0, 0))
        row = {'role': role, 'thread': name, 'pid': key[0], 'tid': key[1],
               'wakes': round((wakes - wakes_before) / taken, 2),
               'cpu': round((ran - ran_before) / taken / 1e7, 3)}
        if row['wakes'] or row['cpu']:
            rows.append(row)
        whole = processes.setdefault(role, {'wakes': 0, 'cpu': 0})
        for value in whole:
            whole[value] = round(whole[value] + row[value], 3)
    return {'processes': processes, 'threads': sorted(rows, key=lambda row: -row['wakes'])}


def host(seen, what='wakes'):
    """The thread of the guest's browser process that runs its host."""
    return sum(row[what] for row in seen['threads']
               if row['role'] == 'browser' and row['thread'] == 'main')


def use(app, guest, base, number):
    times = {name: app.must(name, guest, f'{base}/small?{number}' if name == 'go' else '')
             for name in OPERATIONS}
    # And once more on the new page.
    times['paint-after'] = app.must('paint', guest)
    return times


def rest(app, base, seconds):
    result = {}
    for size in ('small', 'large'):
        app.must('open', 0, f'{base}/{size}')
        time.sleep(5)
        seen = result[size] = watch(app.process.pid, seconds)
        app.must('close')
        print(f'{size} still page: host {host(seen)} wake-ups a second, '
              f'browser process {seen["processes"]["browser"]}', flush=True)
        assert host(seen) < MOST_WAKES_A_SECOND and host(seen, 'cpu') < MOST_CPU_PERCENT, \
            f'the host does not sleep beside a {size} page: {seen}'
    return result


def answers(app, base, seconds, rounds):
    """Left alone, then used, then left alone again."""
    result = []
    app.must('open', 0, f'{base}/small')
    for number in range(rounds):
        time.sleep(seconds)
        result.append(use(app, 0, base, number))
        time.sleep(seconds)
        result[-1]['close'] = app.must('close')
        result[-1]['open'] = app.must('open', 0, f'{base}/small')
    app.must('close')
    return result


def has_audio_service(app):
    return any(role == 'audio-service' for role, *_ in threads(app.process.pid).values())


def still_heard(before, heard, after):
    """The processes that wake more often than before anybody listened, by more than
    a quarter of what a listener adds, or that are busy without waking."""
    def more(role):
        first = before[role]
        added = heard[role]['wakes'] - first['wakes']
        return (added > 20 and after[role]['wakes'] > first['wakes'] + added / 4 or
                after[role]['cpu'] > first['cpu'] + MOST_CPU_PERCENT)
    return [role for role in heard if more(role)]


def sound(app, base, seconds, rounds):
    result = {}
    root = app.process.pid
    app.must('open', 0, f'{base}/small')
    assert app.ask('clock') < 0, 'the clock answered without a handler'
    app.must('attach')
    for _ in range(20):
        app.must('clock')
    assert not has_audio_service(app), 'the clock alone has started an audio service'
    app.must('sound')
    assert app.last['sound']['samples'] == 20 and not app.last['sound']['packets'], app.last

    def packets():
        app.must('sound')
        return app.last['sound']

    def level(name):
        time.sleep(3)
        result[name] = watch(root, seconds)['processes']
        print(name, result[name], flush=True)

    app.must('play')
    level('nobody has listened yet')
    app.must('listen')
    level('somebody listens')
    heard = packets()
    assert heard['packets'] > 50 * seconds, heard
    app.must('leave')
    level('they have left')
    gone = still_heard(result['nobody has listened yet'], result['somebody listens'], result['they have left'])
    assert not gone, f'these still work for a listener who has left: {gone} in {result}'
    left = packets()
    app.must('clock')
    app.must('listen')
    time.sleep(2)
    again = packets()
    assert again['packets'] > left['packets'] and again['last_us'] > left['last_us'], (left, again)
    assert again['generation'] > left['generation'], (left, again)
    app.must('leave')

    def held():
        """Handles of all processes, and threads but for those of the page and of
        Chromium's pools, which grow with their work up to a limit and stay."""
        handles = sum(len(list((Path('/proc') / str(pid) / 'fd').iterdir()))
                      for pid in [root, *descendants(root)] if (Path('/proc') / str(pid)).exists())
        return handles, sum(role != 'renderer' and not name.startswith('ThreadPool')
                            for role, name, *_ in threads(root).values())
    counts = []
    for number in range(rounds):
        app.must('listen')
        if number % 3 == 0:
            app.must('play')  # The page ends or begins to play meanwhile.
        if number % 2:
            time.sleep(.05)
        app.must('leave')
        if number % 20 == 19:
            time.sleep(1)
            counts.append(held())
    result['handles and threads'] = counts
    # The page plays in every other sample, with a few threads and handles of its own.
    assert len(counts) > 5, 'too few starts and stops to compare the first with the last'
    for kind in zip(*counts):
        assert max(kind[-2:]) <= max(kind[:4]), f'starts and stops leave something behind: {counts}'
    last = packets()
    assert last['late'] == last['backwards'] == 0, last
    result['last'] = last
    names = {name for role, name, *_ in threads(root).values() if role == 'app'}
    result['names'] = sorted(names)
    missing = {'AlloySession', 'AlloySupervisor', 'AlloyStream', 'AlloyMedia', 'AlloyIntegrate',
               'AlloyAccess', 'AlloyAccessRead'} - names
    assert not missing, f'threads without a name of their own: {missing} not in {names}'
    app.must('close')
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--check', choices=('all', 'rest', 'answers', 'sound'), default='all')
    parser.add_argument('--seconds', type=float, help='how long a guest is left alone or watched')
    parser.add_argument('--rounds', type=int)
    args = parser.parse_args()
    if any(value is not None and value <= 0 for value in (args.rounds, args.seconds)):
        parser.error('--rounds and --seconds have to be positive')
    out, evidence = args.out.resolve(), args.evidence.resolve()
    evidence.mkdir(parents=True)
    checks = {'rest': lambda app, base: rest(app, base, args.seconds or 10),
              'answers': lambda app, base: answers(app, base, args.seconds or 3, args.rounds or 5),
              'sound': lambda app, base: sound(app, base, args.seconds or 10, args.rounds or 200)}
    with native_consumer_executable(out) as binary, pages() as base:
        compile_consumer(SOURCE, binary, out, evidence)
        for name in checks if args.check == 'all' else [args.check]:
            root = evidence / name
            root.mkdir()
            app = App(binary, out, root)
            try:
                result = checks[name](app, base)
                app.finish()
            finally:
                app.process.kill()
                app.process.wait()
            (root / 'result.json').write_text(json.dumps(result, indent=1) + '\n')
            print(f'GUEST_QUIET_{name.upper()}_PASS', flush=True)
    print('GUEST_QUIET_PASS')


if __name__ == '__main__':
    main()
