#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""The last navigation command of the app wins, however quickly it follows the one before.

After each group of commands the app's requests must have completed once each, and
their status, the latest state, the title with its document and the page itself must
tell the same story. No result depends on how long something takes."""
import argparse
from collections import Counter, defaultdict
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from functools import lru_cache
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import itertools
import json
import multiprocessing
import os
from pathlib import Path
import queue
import shutil
import signal
import socket
import subprocess
import tempfile
import threading
import time
import traceback

from guest_stream_probe import worker_renderers
from guest_test_support.display import environment
from guest_test_support.sdk_compile import compile_consumer, compile_with_sdk
from guest_test_support.session import OwnedProcesses
from workspace import temp_path, validate_output, workspace_path

REPO = Path(__file__).resolve().parents[1]
WORK = workspace_path(REPO)
DATA = REPO / 'tools/testdata/alloy-data'
WAIT = 60  # Only ends a stuck case.
PAUSES = (0, 1, 5, 20)  # Milliseconds between the commands.
SITE, LISTED, NOBODY = 'news.localhost', 'listed.localhost', 'nobody.localhost'
ABORTED, REFUSED, BLOCKED, CRASHED = -3, -102, -20, -10000


HELD_BACK = defaultdict(threading.Event)  # By the query of a page that waits.
WORKER = '<script>window.worker=new Worker(URL.createObjectURL(new Blob([])))</script>'
SCRIPTS = {
    '/self': "<script>let n=0;setInterval(()=>{location.href='/self?'+n+++Math.random()},3)</script>",
    '/again': '<script>setInterval(()=>location.reload(),3)</script>',
    '/stops': '<script>setInterval(()=>window.stop(),3)</script>',
    '/pushes': "<script>let n=0;setInterval(()=>history.pushState(0,'','/pushes?'+n++),3)</script>",
    '/asks': "<script>addEventListener('beforeunload',()=>{})</script>",
    '/page-with-worker': WORKER, '/asks-with-worker': "<script>onbeforeunload=()=>{}</script>" + WORKER,
    '/framed': '<iframe src="/page?in-frame"></iframe>'}


@contextmanager
def site():
    released = threading.Event()

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            path, _, query = self.path.partition('?')
            if path == '/slow':
                time.sleep(0.05)
            if path == '/held':
                HELD_BACK[query].wait(WAIT)
            if path == '/redirect':
                self.send_response(302)
                self.send_header('Location', '/page?' + query)
                self.send_header('Content-Length', '0')
                self.end_headers()
                return
            body = f'<!doctype html><title>{self.path}</title>{SCRIPTS.get(path, "")}<p>Words'.encode()
            self.send_response(200)
            self.send_header('Content-Type', 'text/html')
            if path == '/download':
                self.send_header('Content-Disposition', 'attachment; filename=file.txt')
            if path != '/half':  # Its end never comes.
                self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            self.wfile.flush()
            if path == '/half':
                released.wait(2)
                self.close_connection = True

        def do_POST(self):
            self.rfile.read(int(self.headers['Content-Length']))
            self.do_GET()

        def log_message(self, *_args):
            pass

    class Server(ThreadingHTTPServer):
        daemon_threads, request_queue_size = True, 256

        def handle_error(self, *_args):
            pass
    server = Server(('127.0.0.1', 0), Handler)
    thread = threading.Thread(target=server.serve_forever)
    thread.start()
    try:
        yield server.server_port
    finally:
        released.set()
        server.shutdown()
        thread.join()
        server.server_close()


class Guest:
    def __init__(self, binary, library, root, data):
        self.events, self.incoming, self.completions = [], queue.Queue(), Counter()
        self.library, self.given_up, self.titles = library, 0, {}
        self.stderr = (root / 'stderr.log').open('x')
        self.process = subprocess.Popen([binary, 'memory', str(data)], cwd=library, text=True, bufsize=1,
                                        env=environment(root / 'env', library), stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, stderr=self.stderr)
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()

    def _read(self):
        for line in self.process.stdout:
            self.incoming.put(json.loads(line))
        self.incoming.put(None)

    def send(self, *words):
        self.process.stdin.write(' '.join(map(str, words)) + '\n')

    def wait(self, event, view, matches=lambda row: True, after=0, limit=WAIT):
        end = time.monotonic() + limit
        while True:
            for row in self.events[after:]:
                if row['event'] == event and row['view'] == view and matches(row):
                    return row
            after = max(after, len(self.events))
            try:
                row = self.incoming.get(timeout=max(0, end - time.monotonic()))
            except queue.Empty:
                raise TimeoutError(f'{event} of {view} never came') from None
            assert row, f'the app ended with {self.process.wait()}'
            self.events.append(row)
            if row['event'] == 'load' and row['request']:
                self.completions[row['view'], row['request']] += 1
            if row['event'] == 'title':
                self.titles[row['view']] = row['document'], row['title']

    def look(self, view):
        """The page itself, and all states until now."""
        after = len(self.events)
        self.send('look', view)
        self.wait('settled', view, after=after)
        return self.wait('look', view, after=after)['page']

    def load(self, view, url):
        after = len(self.events)
        self.send('run', 0, f'{view}=go:{url}')
        request = self.wait('asked', view, after=after)['request']
        return self.wait('load', view, lambda row: row['request'] == request, after)

    def quit(self):
        self.send('quit')
        self.wait('closed', '')
        self.process.stdin.close()
        assert self.process.wait(WAIT) == 0

    def close(self):
        if self.process.poll() is None:
            self.process.kill()
            self.process.wait()
        self.stderr.close()


GO, PLACE = 'go:/page?@', 'go:/page?*#place'
OTHERS = {'slow page': 'go:/slow?@', 'redirect': 'go:/redirect?@', 'download': 'go:/download?@',
          'error': f'go:http://{NOBODY}:CLOSED/?@', 'blocked page': f'go:http://{LISTED}:PORT/page?@',
          'page without an end': 'go:/half?@'}
HISTORY = ('one', 'two', 'three', 'four')  # The view shows the third one.


class Kind:
    """Commands that follow each other. @ stands for a number of its own in each address, * for that of the group.

    |start| is the page that the view shows first, |then| a command after it, and |history| the path of pages before
    and after the present one. |ends| says which of these the view may show in the end, and @ stands for the pages
    that the commands name. |dies| says when all renderers are killed: 'before' the command or 'after' it. With
    'alone' only the one of the page is, and the server does not answer the command before the app knows."""
    def __init__(self, *commands, start=None, then=None, history=None, ends='@', dies=None):
        self.commands, self.start, self.then, self.history, self.ends = commands, start, then, history, ends.split()
        self.dies = dies


KINDS = {'page, page': Kind(GO, GO), 'ten pages': Kind(*[GO] * 10),
         'the same page twice': Kind('go:/page?*', 'go:/page?*')}
KINDS |= {f'{name}, page': Kind(command, GO) for name, command in OTHERS.items()}
KINDS |= {f'page, {name}': Kind(GO, OTHERS[name], history='/page', ends='@ three')
          for name in ('download', 'error', 'blocked page')}
for asks, path in (('', '/page'), (' (the page asks before it is left)', '/asks')):
    KINDS |= {f'page, page{asks}' if asks else 'page, page after history': Kind(GO, GO, history=path),
              # When the page has come already, back leads to the one before it.
              f'page, back{asks}': Kind(GO, 'back', history=path, ends='two three'),
              f'page, forward{asks}': Kind(GO, 'forward', history=path, ends='four @'),
              f'page, reload{asks}': Kind(GO, 'reload', history=path, ends='three @'),
              f'page, stop{asks}': Kind(GO, 'stop', history=path, ends='three @'),
              f'page, forward to nothing{asks}': Kind(GO, 'forward', start=path + '?@')}
    KINDS |= {f'{name}, page{asks}': Kind(name, GO, history=path) for name in ('back', 'forward', 'reload', 'stop')}
KINDS |= {'back, back': Kind('back', 'back', history='/page', ends='one'),
          "page, reload of a form's answer": Kind(GO, 'reload', start='/page?@', then='form:/page?sent-*'),
          'reload, reload': Kind('reload', 'reload', history='/page', ends='three'),
          'ten of all': Kind(GO, 'back', GO, 'reload', GO, 'stop', 'forward', GO, 'back', GO, history='/page'),
          'page, back in a frame': Kind(GO, 'back', start='/framed?@', then='frame:/page?in-frame-*', ends='start'),
          'back in a frame, page': Kind('back', GO, start='/framed?@', then='frame:/page?in-frame-*'),
          # When the page has come already, back leads to the last place of the one before it.
          'page, back within the page': Kind(GO, 'back', start='/page?@', then=PLACE, ends='start then'),
          'back within the page, page': Kind('back', GO, start='/page?@', then=PLACE),
          'page, place on the page': Kind(GO, PLACE, start='/page?@', ends='then', then=PLACE),
          'place on the page, page': Kind(PLACE, GO, start='/page?@'),
          'two views': Kind(f'v={GO}', f'w={GO}', f'v={GO}', f'w={GO}')}
# What the page does by itself at the same time.
KINDS |= {f'a page that {what}, page': Kind(GO, start=f'/{path}?@') for what, path in (
    ('goes on by itself', 'self'), ('reloads itself', 'again'), ('stops itself', 'stops'), ('pushes states', 'pushes'))}
KINDS |= {'the page goes on after a click, page': Kind('page:/page?own-@', GO),
          'the page goes on after a click, back': Kind('page:/page?own-@', 'back', history='/page', ends='two three'),
          'the page goes on after a click, reload': Kind('page:/page?own-@', 'reload', history='/page',
                                                         ends='three @')}
for asks, path in (('', '/page'), (' (the page asks before it is left)', '/asks')):
    KINDS |= {f'the page dies, page{asks}': Kind(GO, start=f'{path}?@', dies='before'),
              f'page, the page dies{asks}': Kind(GO, start=f'{path}?@', dies='after'),
              f'page to wait for, the page dies{asks}': Kind('go:/held?@', start=f'{path}-with-worker?@', dies='alone'),
              f'the page dies, reload{asks}': Kind('reload', history=path, ends='three', dies='before'),
              f'the page dies, back{asks}': Kind('back', history=path, ends='two', dies='before'),
              f'back, the page dies{asks}': Kind('back', history=path, ends='two', dies='after')}
# What a page at such an address ends with. The others end with 200.
STATUS = {'/download': ABORTED, f'http://{NOBODY}': REFUSED, f'http://{LISTED}': BLOCKED}
HELD = socket.socket()


@lru_cache
def closed_port():
    """A port of this machine that refuses every connection for as long as this program runs."""
    HELD.bind(('127.0.0.1', 0))  # Nobody listens.
    return HELD.getsockname()[1]


def address(port, text, number):
    """The full address of a command's page."""
    for name, value in (('PORT', port), ('CLOSED', closed_port()), ('@', number)):
        text = text.replace(name, str(value))
    return text if text.startswith('http') else f'http://{SITE}:{port}{text}'


def commands_of(kind, port, number):
    """The commands of a group as (view, command), each with addresses of its own."""
    result = []
    for index, command in enumerate(kind.commands):
        view, command = command.split('=', 1) if command[:2] in ('v=', 'w=') else ('v', command)
        verb, colon, text = command.partition(':')
        result.append((view, verb + colon + (
            address(port, text.replace('*', str(number)), f'{number}-{index}') if colon else '')))
    return result


def landed(url):
    """Where a page of this address ends. A redirect leads to another page."""
    return url.replace('/redirect?', '/page?')


def is_right(status, command):
    """Whether a command that was carried out may end with |status|. Zero stands for a page that stayed."""
    if command.startswith('go:') and '#' not in command:
        return status == next((status for part, status in STATUS.items() if part in command), 200)
    return status in (200, 0)


def places(kind, names, commands):
    """The addresses that the view may show in the end."""
    last = commands[-1]
    if last.startswith('go:') and not is_right(ABORTED, last):  # Everything but a download has a page of its own.
        return {landed(last[3:])}
    named = {landed(command.partition(':')[2]) for command in commands if ':' in command}
    return {names[end] for end in kind.ends if end != '@'} | (named if '@' in kind.ends else set())


def judge(rows, commands, page, titled, allowed):
    """What is wrong with the story of one view, or None. |rows| are its events since the first command, |page| is
    what the page says about itself, |titled| the last title that the app heard, with its document, and |allowed| are
    the addresses that the view may show in the end."""
    asked = {row['request']: row['command'] for row in rows if row['event'] == 'asked' and row['request']}
    loads = {}
    for row in rows:
        if row['event'] == 'load' and row['request'] >= min(asked, default=1):
            if row['request'] in loads:
                return 'a request completed twice'
            loads[row['request']] = row
    if set(loads) != set(asked):
        return 'a request never completed'
    if any(row['status'] != ABORTED and not is_right(row['status'], asked[request]) for request, row in loads.items()):
        return 'a status is wrong'
    documents = [loads[request]['document'] for request in sorted(loads) if loads[request]['document']]
    if documents != sorted(documents):
        return 'an earlier command has the later document'
    state = [row for row in rows if row['event'] == 'state'][-1:]
    here, _, title = page.partition(' ')
    failed = here.startswith('chrome-error:')
    if failed and state:
        here = state[0]['url']  # An error page does not know which address it stands for.
    if state and state[0]['loading']:
        return 'it says that it is still loading'
    if state and state[0]['url'] != here:
        return 'the state names another page'
    last, load = commands[-1], loads[max(asked)] if asked else None
    if last == 'stop':
        return None if here in allowed else 'the view shows another page'
    if last.startswith('go:') and not is_right(load['status'], last):
        return 'the last command was cancelled'
    if here not in allowed:
        return 'the view shows another page'
    if load['status'] == ABORTED and not load['document']:
        # It had nothing to do, so the command before it counts.
        before = [loads[request] for request in sorted(loads)[:-1]]
        return None if before and before[-1]['status'] == 200 else 'the last page was called cancelled'
    if not is_right(load['status'], last):
        return 'the last command was cancelled'
    stayed = load['status'] == ABORTED  # A download. The page has told its title before.
    if not failed and titled != (titled[0] if stayed else load['document'], title):
        return 'the title belongs to another document'
    return None


def prepare(guest, port, kind, number):
    """Brings the view to where the commands find it. Returns the addresses that |kind| can end at by name."""
    names = {}
    if kind.history:  # Pages before and after the present one.
        for name in HISTORY:
            names[name] = address(port, f'{kind.history}?{name}-@', number)
            guest.load('v', names[name])
        after = len(guest.events)
        guest.send('run', 0, 'v=back')
        guest.wait('load', 'v', after=after)
    if kind.start:
        names['start'] = address(port, kind.start, number)
        after = len(guest.events)
        guest.send('run', 0, f'v=go:{names["start"]}')
        guest.wait('state', 'v', lambda row: row['url'].startswith(names['start'].partition('?')[0]), after)
    if kind.then:
        rest(guest, 'v')
        verb, _, text = kind.then.partition(':')
        names['then'] = address(port, text.replace('*', str(number)), number)
        after = len(guest.events)
        guest.send('run', 0, f'v={verb}:{names["then"]}')
        if verb == 'go':
            guest.wait('load', 'v', after=after)
        else:
            guest.wait('state', 'v', lambda row: row['loading'], after)
        rest(guest, 'v')
    return names


def rest(guest, view):
    """Waits until the view says that nothing loads any more. Returns what the page says about itself then."""
    page, end = guest.look(view), time.monotonic() + WAIT
    while next((row['loading'] for row in reversed(guest.events)
                if row['event'] == 'state' and row['view'] == view), False):
        try:
            guest.wait('state', view, after=len(guest.events), limit=end - time.monotonic())
        except TimeoutError:
            break
        page = guest.look(view)
    return page


def with_worker(processes):
    """The process, as a file descriptor, of the page that has a worker."""
    end = time.monotonic() + WAIT
    while time.monotonic() < end:
        if found := worker_renderers(processes):
            return found[0][1]
        time.sleep(0.01)
    raise AssertionError('no page has a worker')


def around_the_end(guest, kind, command, pause):
    """Gives a command around the end of the page's process. Returns how it completed."""
    after, processes = len(guest.events), OwnedProcesses(guest.process.pid, guest.library)
    try:
        if kind.dies == 'before':
            processes.kill_all('renderer')
            time.sleep(pause / 1000)
        page = with_worker(processes) if kind.dies == 'alone' else None
        guest.send('run', 0, f'v={command}')
        request = guest.wait('asked', 'v', after=after)['request']
        if kind.dies == 'after':
            time.sleep(pause / 1000)
            processes.kill_all('renderer')
        if kind.dies == 'alone':
            time.sleep(pause / 1000)
            signal.pidfd_send_signal(page, signal.SIGKILL)
            guest.wait('gone', 'v', after=after)
            HELD_BACK[command.partition('?')[2]].set()
        return guest.wait('load', 'v', lambda row: row['request'] == request, after)
    finally:
        processes.close()


def group(guest, port, kind, number, pause):
    commands = commands_of(kind, port, number)
    views = sorted({view for view, _ in commands})
    names = prepare(guest, port, kind, number)
    guest.look(views[0])
    after = len(guest.events)
    if kind.dies:
        rest(guest, 'v')
        after = len(guest.events)
        status = around_the_end(guest, kind, commands[0][1], pause)['status']
        guest.given_up += status == CRASHED
        if status != 200 and (status != CRASHED or kind.dies == 'alone'):
            return f'the command ended with {status}'
        if kind.dies == 'after' or status == CRASHED:
            # The page has ended, before or after the command had. The next one brings a new one.
            guest.wait('gone', 'v', after=after)
            later = guest.load('v', address(port, '/page?later-@', number))['status']
            return None if later == 200 else f'the command after the end ended with {later}'
    else:
        guest.send('run', pause * 1000, *(f'{view}={command}' for view, command in commands))
    found = []
    for view in views:
        mine = [command for each, command in commands if each == view]
        for command in set(mine):
            guest.wait('asked', view, lambda row: row['command'] == command, after)
        requests = [row['request'] for row in guest.events[after:]
                    if row['event'] == 'asked' and row['view'] == view and row['request']]
        while len(requests) < sum(not command.startswith(('stop', 'page:', 'frame:')) for command in mine):
            row = guest.wait('asked', view, lambda row: row['request'] and row['request'] not in requests, after)
            requests.append(row['request'])
        try:
            for request in requests:
                guest.wait('load', view, lambda row: row['request'] == request, after, limit=10)
        except TimeoutError:
            found.append('a request never completed')
            continue
        page = rest(guest, view)
        wrong = judge([row for row in guest.events[after:] if row['view'] == view], mine, page,
                      guest.titles.get(view), places(kind, names, mine))
        if wrong:
            found.append(wrong)
    return found[0] if found else None


def run_kind(context, name, pause, numbers):
    """How often each thing went wrong in the groups of these |numbers|, and the events of the first one. No other run
    has the same numbers, as all of them ask one server at the same time."""
    root = Path(tempfile.mkdtemp(prefix='quick-', dir=temp_path(WORK)))
    data, wrong, example, guest = root / 'data', Counter(), None, None
    shutil.copytree(DATA, data)
    with next(data.glob('lists/components/*/list.txt')).open('a') as rules:
        rules.write(f'\n||{LISTED}^\n')
    try:
        guest = Guest(context['binary'], context['library'], root, data)
        guest.wait('active', '')
        for view in 'vw':
            guest.send('view', view)
            guest.wait('ready', view)
            guest.load(view, f'http://{SITE}:{context["port"]}/page?start')
        for number in numbers:
            after = len(guest.events)
            error = group(guest, context['port'], KINDS[name], number, pause)
            if error:
                wrong[error] += 1
                example = example or guest.events[after:]
            guest.events.clear()
        guest.quit()
        twice = [each for each, times in guest.completions.items() if times > 1]
        assert not twice, f'completed more than once: {twice[:9]}'
    except Exception as error:  # Every kind runs, and each says what is wrong.
        wrong[f'{type(error).__name__}: {str(error)[:300]}'] += 1
        example = example or [traceback.format_exc()]
    finally:
        if guest:
            guest.close()
        shutil.rmtree(root, ignore_errors=True)
    return dict(kind=name, pause=pause, count=len(numbers), wrong=dict(wrong), example=example,
                given_up=guest.given_up if guest else 0)


def burn():
    while True:
        pass


@contextmanager
def busy(active):
    burners = [multiprocessing.Process(target=burn, daemon=True) for _ in range(2 * os.cpu_count() if active else 0)]
    for each in burners:
        each.start()
    try:
        yield
    finally:
        for each in burners:
            each.kill()


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument('--out', type=Path)
    source.add_argument('--sdk', type=Path)
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--kind', action='append', choices=KINDS)
    parser.add_argument('--count', type=int, default=20, help='groups of each kind and pause')
    parser.add_argument('--busy', action='store_true', help='keep every processor busy meanwhile')
    parser.add_argument('--jobs', type=int, default=4, help='guests at the same time')
    args = parser.parse_args(argv)
    evidence = args.evidence.absolute()
    evidence.mkdir(parents=True)
    program = REPO / 'tools/guest_test_support/quick_navigation_probe.cc'
    if args.out:
        library = args.out.resolve()
        validate_output(WORK, library, REPO)
        binary = library / 'alloy_guest_quick_navigation'
        compile_consumer(program, binary, library, evidence)
    else:
        library = (args.sdk / 'lib').resolve()
        binary = library / 'alloy_guest_quick_navigation'
        compile_with_sdk(program, binary, args.sdk.resolve(), evidence)
    closed_port()  # Before several threads ask for it.
    with site() as port, busy(args.busy), ThreadPoolExecutor(args.jobs) as pool:
        context = dict(binary=binary, library=library, port=port)
        runs = [pool.submit(run_kind, context, name, pause, range(run * args.count, (run + 1) * args.count))
                for run, (name, pause) in enumerate(itertools.product(args.kind or KINDS, PAUSES))]
        rows = [run.result() for run in runs]
    binary.unlink()
    (evidence / 'results.json').write_text(json.dumps(rows, indent=1) + '\n')
    bad = 0
    for name in args.kind or KINDS:
        mine = [row for row in rows if row['kind'] == name]
        lost = [sum(row['wrong'].values()) for row in mine]
        bad += sum(lost)
        reasons = sum((Counter(row['wrong']) for row in mine), Counter())
        print('PASS' if not sum(lost) else 'FAIL', name, '| wrong of', args.count, 'with',
              ', '.join(f'{pause} ms: {number}' for pause, number in zip(PAUSES, lost)),
              '|' if reasons else '', '; '.join(f'{text} ({number})' for text, number in reasons.items()),
              f'| ended with the page {[row["given_up"] for row in mine]}' if KINDS[name].dies else '', flush=True)
    if bad:
        raise SystemExit(1)
    print('GUEST_QUICK_NAVIGATION_PASS')


if __name__ == '__main__':
    main()
