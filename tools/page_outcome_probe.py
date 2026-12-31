#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""What leaves the browser because of a page of a regular view, in every storage mode.

reports    A page asks for reports about broken rules, its speed and its crash, and none
           arrives. A verification build with a profile on the disk logs what the guard
           refused, which proves that this page provokes them.
wake-lock  A page's wake lock reaches the screensaver service of the desktop and is given
           back, without asking a portal.
script     Pages see no interface for an assistant in the browser, unless the app asks. Every
           name that a page and its worker see goes to interfaces.json; compare it with
           the one of the last release at every update of Chromium."""
import argparse
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import shutil
import signal
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import traceback

from guest_test_support.sdk_compile import compile_consumer, compile_with_sdk
from regular_download_probe import App, crash_stack
from workspace import temp_path, validate_output, workspace_path

REPO = Path(__file__).resolve().parents[1]
WORK = workspace_path(REPO)
SUPPORT = REPO / 'tools/guest_test_support'
DESKTOP = REPO / 'tools/testdata/autolock_service.py'
MODES = ('default', 'stateless', 'memory', 'encrypted')
WAIT = 60  # Only ends a stuck case; no result depends on how long something takes.
DELIVERY = 75  # Chromium sends collected reports once a minute.
KINDS = ('rules', 'speed', 'crash-reporting')
PAGE = b"""<!doctype html><meta charset=utf-8><title>probe</title><body><p>Words of the page</p>
<img src="/refused.png"><script>performance.mark('words')</script>"""


def report_headers(port):
    """Every way a page has to ask for reports."""
    place = f'https://localhost:{port}/report'
    legacy = [{'group': 'network', 'max_age': 600, 'endpoints': [{'url': f'{place}/network'}]}]
    return {
        'Reporting-Endpoints': ', '.join(f'{kind}="{place}/{kind}"' for kind in KINDS),
        'Report-To': ', '.join(map(json.dumps, legacy)),
        'NEL': json.dumps({'report_to': 'network', 'max_age': 600, 'success_fraction': 1.0}),
        'Content-Security-Policy': "img-src 'none'; report-to rules",
        'Performance-Observer': 'report-to="speed", entry-types=("navigation" "mark" '
                                '"visibility-state" "largest-contentful-paint"), include-user-timing=("words")',
    }


def refused_reports(log):
    """The kinds of reports in a guard log."""
    rows = [json.loads(line) for line in log.splitlines() if line.strip()]
    return {row['endpoint'].rpartition('/')[2] for row in rows if row['annotation_id'] == 'reporting'}


def judge_reports(arrived, refused, product, mode):
    """`arrived` and `refused` are kinds of reports. Returns what is wrong with them."""
    if arrived:
        return f'reports left: {sorted(arrived)}'
    if product or mode == 'stateless':
        return f'a guard log or an attempt that must not be: {sorted(refused)}' if refused else None
    if mode == 'default' and not {'rules', 'speed'} <= refused:
        return f'the page provokes no report, so nothing is proven: {sorted(refused)}'
    return None  # The others keep no log.


def inhibitions(log):
    """What the desktop's screensaver service was asked, in order."""
    return [line.split()[0] for line in log.splitlines() if line.startswith(('INHIBIT ', 'UNINHIBIT '))]


@contextmanager
def server(root):
    """HTTPS, because reports and wake locks need it. Yields the port, what arrived and a switch
    that makes the browser accept the key."""
    key, certificate = root / 'key.pem', root / 'certificate.pem'
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '2', '-subj',
                    '/CN=localhost', '-addext', 'subjectAltName=DNS:localhost', '-keyout', str(key),
                    '-out', str(certificate)], check=True, capture_output=True)
    public = subprocess.run(['openssl', 'x509', '-in', str(certificate), '-pubkey', '-noout'],
                            check=True, capture_output=True).stdout
    der = subprocess.run(['openssl', 'pkey', '-pubin', '-outform', 'DER'], input=public, check=True,
                         capture_output=True).stdout
    pin = subprocess.run(['openssl', 'dgst', '-sha256', '-binary'], input=der, check=True, capture_output=True).stdout
    pin = subprocess.run(['openssl', 'base64', '-A'], input=pin, check=True, capture_output=True).stdout.decode()
    arrived = []

    class Handler(BaseHTTPRequestHandler):
        def answer(self, body=b'', headers=()):
            self.send_response(200)
            self.send_header('Content-Type', 'text/html')
            self.send_header('Content-Length', str(len(body)))
            for name, value in dict(headers).items():
                self.send_header(name, value)
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            arrived.append((self.path, ''))
            self.answer(PAGE, report_headers(self.server.server_port) if self.path == '/reported' else ())

        def do_POST(self):
            body = self.rfile.read(int(self.headers.get('Content-Length') or 0))
            arrived.append((self.path, body.decode(errors='replace')))
            self.answer()

        def log_message(self, *_args):
            pass

    web = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    web.daemon_threads = True
    web.handle_error = lambda *_args: None
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(certificate, key)
    web.socket = tls.wrap_socket(web.socket, server_side=True, do_handshake_on_connect=False)
    thread = threading.Thread(target=web.serve_forever)
    thread.start()
    try:
        yield web.server_port, arrived, f'--ignore-certificate-errors-spki-list={pin}'
    finally:
        web.shutdown()
        thread.join()
        web.server_close()


@contextmanager
def desktop(root, evidence):
    """A private session bus with a screensaver service. Yields its address, the log of the
    service and the log of everything that was said on the bus."""
    asked, traffic = evidence / 'desktop.log', evidence / 'bus.log'
    processes = []

    def run(words, log=None, **more):
        with (log or Path(os.devnull)).open('wb') as file:
            process = subprocess.Popen(words, stdout=more.pop('stdout', file), stderr=subprocess.STDOUT, **more)
        processes.append(process)
        return process
    bus = run(['dbus-daemon', '--session', '--nofork', '--print-address', f'--address=unix:path={root}/bus'],
              stdout=subprocess.PIPE, text=True)
    try:
        address = bus.stdout.readline().strip()
        run(['dbus-monitor', '--address', address], traffic)
        until(lambda: b'NameAcquired' in traffic.read_bytes(), 'the bus monitor did not start')
        run([sys.executable, str(DESKTOP)], asked, env=dict(os.environ, DBUS_SESSION_BUS_ADDRESS=address))
        until(lambda: b'READY_AUTOLOCK_BUS' in asked.read_bytes(), 'the screensaver service did not start')
        yield address, asked, traffic
    finally:
        for process in reversed(processes):
            process.terminate()
            process.wait()
        bus.stdout.close()


def until(check, why):
    deadline = time.monotonic() + WAIT
    while not check():
        assert time.monotonic() < deadline, why
        time.sleep(0.05)


def open_view(app, mode, root, url):
    app.ask('context', 'context', 'context', mode=mode, path=str(root / 'profile'))
    folder = root / 'folder'
    folder.mkdir(exist_ok=True)
    app.send('view', 'view', context='context', url=url, folder=str(folder))
    app.wait('loaded', 'view', lambda row: row['url'] == url and row['status'] == 200)


def ask(app, code):
    """The value of a promise or an expression in the page."""
    after = len(app.events)
    app.send('script', 'view', code="Promise.resolve().then(() => (" + code + ")).then("
             "value => console.log('answer ' + JSON.stringify(value)), error => console.log('refused ' + error))")
    row = app.wait('console', 'view', lambda row: row['text'].startswith(('answer ', 'refused ')), after)
    assert row['text'].startswith('answer '), row['text']
    return json.loads(row['text'][len('answer '):])


def processes():
    """Parent and command line of every process. Sandboxed ones hide more than that."""
    found = {}
    for folder in Path('/proc').glob('[0-9]*'):
        try:
            parent = int((folder / 'stat').read_text().rpartition(')')[2].split()[1])
            found[int(folder.name)] = parent, (folder / 'cmdline').read_bytes()
        except OSError:  # It has ended.
            continue
    return found


def renderers(browser, table):
    """The renderer processes below a browser process."""
    def below(process):
        while process in table:
            process = table[process][0]
            if process == browser:
                return True
        return False
    return sorted(process for process, (_, words) in table.items() if b'--type=renderer' in words and below(process))


def reports(start, mode, root, evidence, product):
    with server(root) as (port, arrived, trust):
        site = f'https://localhost:{port}'
        # Stands for an app that turns on what Brave leaves off, and for a page that takes
        # part in Chromium's trial of reports about its speed.
        app = start(trust, '--enable-features=BraveReportingAPI,DeclarativePerformanceObserver',
                    extra={'PROBE_PROFILE_ON_DISK': str(root / 'app/regular')})
        open_view(app, mode, root, site + '/reported')
        ask(app, "fetch('/control', {method: 'POST', body: 'words'}).then(answer => answer.status)")
        assert ('/control', 'words') in arrived, 'the server misses requests'
        after = len(app.events)
        app.send('load', 'view', url=site + '/next')  # Leaving a page sends its reports.
        app.wait('loaded', 'view', lambda row: row['url'] == site + '/next', after)
        after = len(app.events)
        app.send('load', 'view', url=site + '/reported')
        app.wait('loaded', 'view', lambda row: row['url'] == site + '/reported', after)
        ask(app, '6 * 7')
        ended = renderers(app.process.pid, processes())
        assert ended, 'no renderer found'
        for process in ended:
            os.kill(process, signal.SIGSEGV)
        time.sleep(DELIVERY)
        assert app.process.poll() is None, 'the browser ended'
        came = [(path, body) for path, body in arrived if path.startswith('/report/')]
        (evidence / 'reports.json').write_text(json.dumps(came, indent=1) + '\n')
        log = ''.join(path.read_text() for path in root.rglob('alloy-guard.log'))
        (evidence / 'guard.log').write_text(log)
        refused = refused_reports(log)
        wrong = judge_reports({path.rpartition('/')[2] for path, _ in came}, refused, product, mode)
        assert not wrong, wrong
        return dict(refused=sorted(refused), renderers=len(ended))


def wake_lock(start, mode, root, evidence, _product):
    with server(root) as (port, _arrived, trust), desktop(root, evidence) as (address, asked, traffic):
        app = start(trust, bus=address)
        open_view(app, mode, root, f'https://localhost:{port}/page')
        assert ask(app, "navigator.wakeLock.request('screen').then(lock => { window.lock = lock; return lock.type })") == 'screen'
        until(lambda: inhibitions(asked.read_text()) == ['INHIBIT'], 'the desktop never heard of the wake lock')
        assert ask(app, 'window.lock.release().then(() => window.lock.released)')
        until(lambda: inhibitions(asked.read_text()) == ['INHIBIT', 'UNINHIBIT'], 'the wake lock was not given back')
        text = traffic.read_text(errors='replace')
        assert 'org.freedesktop.portal.Inhibit' not in text, 'a portal was asked'
        return dict(asked=asked.read_text().splitlines())


# What a page needs to offer its tools, by script and by a form.
ASSISTANT = """['modelContext' in document, 'modelContext' in navigator, 'ModelContext' in window,
    'Tool' in window, 'ToolActivatedEvent' in window, 'agentInvoked' in SubmitEvent.prototype]"""

NAMES = """(() => {
    const names = new Set();
    for (let object = globalThis; object && object !== Object.prototype; object = Object.getPrototypeOf(object))
        for (const name of Object.getOwnPropertyNames(object)) names.add(name);
    for (const name of Object.getOwnPropertyNames(globalThis).filter(name => /^[A-Z]/.test(name))) {
        const value = globalThis[name];
        if (!value || !['function', 'object'].includes(typeof value)) continue;
        for (const [holder, mark] of [[value, '.'], [value.prototype, '#']])
            if (holder) for (const member of Object.getOwnPropertyNames(holder)) names.add(name + mark + member);
    }
    return [...names].sort();
})()"""
INTERFACES = """new Promise((yes, no) => {
    const source = 'postMessage(' + NAMES + ')';
    const worker = new Worker(URL.createObjectURL(new Blob([source])));
    worker.onerror = event => no(event.message);
    worker.onmessage = event => yes({page: eval(NAMES), worker: event.data});
}).then(names => fetch('/names', {method: 'POST', body: JSON.stringify(names)})).then(answer => answer.status)
""".replace('NAMES', json.dumps(NAMES))


def script(start, mode, root, evidence, _product):
    with server(root) as (port, arrived, trust):
        seen = {}
        for asked in (False, True):
            app = start(trust, *(['--enable-features=WebMCP'] if asked else []))
            open_view(app, mode, root, f'https://localhost:{port}/page')
            seen[asked] = ask(app, ASSISTANT)
            if not asked:
                assert ask(app, INTERFACES) == 200
            app.quit()
        names = json.loads(next(body for path, body in arrived if path == '/names'))
        (evidence / 'interfaces.json').write_text(json.dumps(names, indent=0) + '\n')
        assert not any(seen[False]), seen
        assert seen[True][0] and seen[True][-1], ('the names are out of date, so nothing is proven', seen)
        return {name: len(found) for name, found in names.items()}


CASES = {'reports': reports, 'wake-lock': wake_lock, 'script': script}


def run_case(context, mode, case):
    evidence = context['evidence'] / f'{case}-{mode}'
    evidence.mkdir(parents=True)
    root = Path(tempfile.mkdtemp(prefix='po-', dir=temp_path(WORK)))
    row, app = dict(case=case, mode=mode), None

    def start(*switches, **options):
        nonlocal app
        app = App(context['binary'], context['library'], root, switches=switches, **options)
        return app
    try:
        row.update(pass_=True, detail=CASES[case](start, mode, root, evidence, context['product']))
    except Exception as error:
        errors = root / 'stderr.log'
        text = errors.read_text(errors='replace') if errors.exists() else ''
        row.update(pass_=False, error=f'{type(error).__name__}: {error}'[:900], stack=crash_stack(text),
                   trace=traceback.format_exc()[-1500:])
    finally:
        if app:
            app.close()
            (evidence / 'events.json').write_text('\n'.join(json.dumps(event) for event in app.events) + '\n')
            shutil.copy(root / 'stderr.log', evidence / 'stderr.log')
        shutil.rmtree(root, ignore_errors=True)
    (evidence / 'result.json').write_text(json.dumps(row, indent=1) + '\n')
    print('PASS' if row['pass_'] else 'FAIL', case, mode, json.dumps(row['detail']) if row['pass_'] else
          ' | '.join([row['error'][:400], *row['stack'][:4]]), flush=True)
    return row


def is_product(out):
    """Whether a build in the workspace is one for users."""
    return 'alloy_enable_diagnostic_logging=true' not in (out / 'args.gn').read_text().replace(' ', '')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    where = parser.add_mutually_exclusive_group(required=True)
    where.add_argument('--out', type=Path, help='a build in this workspace')
    where.add_argument('--sdk', type=Path, help='an unpacked SDK; needs no Chromium build')
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--case', action='append', choices=CASES)
    parser.add_argument('--mode', action='append', choices=MODES)
    args = parser.parse_args()
    evidence = args.evidence.resolve()
    assert evidence.is_relative_to(WORK) and Path(os.environ['TMPDIR']).resolve() == temp_path(WORK)
    evidence.mkdir(parents=True)
    source = SUPPORT / 'regular_download_probe.cc'
    if args.sdk:
        library, product = args.sdk.resolve() / 'lib', True
        compile_with_sdk(source, library / 'alloy_page_outcome_probe', args.sdk.resolve(), evidence)
    else:
        library, product = args.out.resolve(), is_product(args.out.resolve())
        validate_output(WORK, library, REPO)
        compile_consumer(source, library / 'alloy_page_outcome_probe', library, evidence)
    context = dict(binary=library / 'alloy_page_outcome_probe', library=library, evidence=evidence, product=product)
    rows = [run_case(context, mode, case) for case in args.case or CASES for mode in args.mode or MODES]
    (evidence / 'results.json').write_text(json.dumps(rows, indent=1) + '\n')
    failed = [row for row in rows if not row['pass_']]
    print(f'{len(rows) - len(failed)} passed, {len(failed)} failed', flush=True)
    if failed:
        return 1
    print('PAGE_OUTCOMES_PASS', flush=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
