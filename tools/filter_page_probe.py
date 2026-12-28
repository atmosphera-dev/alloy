#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""What filter lists do to real pages of regular views: advertisements that are in the
page from its beginning or come later stay hidden, on the first page of a view as on
every other one, and a redirect through a tracker goes straight to its target."""
import argparse
from contextlib import contextmanager, suppress
import fcntl
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import shutil
import signal
import tempfile
import threading
import time
import traceback
from urllib.parse import quote

from guest_test_support.sdk_compile import compile_consumer, compile_with_sdk
from regular_download_probe import App, Missing, crash_stack
from workspace import temp_path, validate_output, workspace_path

REPO = Path(__file__).resolve().parents[1]
WORK = workspace_path(REPO)
SUPPORT = REPO / 'tools/guest_test_support'
DATA = REPO / 'tools/testdata/alloy-data'
MODES = ('default', 'stateless', 'memory', 'encrypted')
SITE, OTHER, ADS = 'news.localhost', 'shop.localhost', 'adserver.localhost'
WRAPPER, TARGET = 'wrapper.localhost', 'target.localhost'
AGGRESSIVE, STANDARD, ALLOW = range(3)
WAIT = 60  # Only ends a stuck case; no result depends on how long something takes.
RULES = f"""! Rules of the filter page probe
{SITE}##.site-ad
{OTHER}##.site-ad
##[data-any-ad]
##.ClassAd
###IdAd
##.LateAd
##.BesideAd
||{ADS}^*/blocked
"""
DEBOUNCE = [{'include': [f'*://{WRAPPER}/*'], 'exclude': [], 'action': 'redirect', 'param': 'url'}]
# Each holds something from another site, and nothing of the page's own comes after it: Brave shows
# what a rule of its standard mode hides again if it, or what follows it, has something of the site.
ADVERTS = {'site': 'class="site-ad"', 'attribute': 'data-any-ad', 'class': 'class="ClassAd"', 'id': 'id="IdAd"'}


def page(port, framed=True):
    def block(name, attributes):
        return (f'<div {attributes} data-name="{name}"><iframe width=80 height=20 '
                f'src="http://{ADS}:{port}/advert"></iframe></div>')
    frame = '<iframe id="inner" width=300 height=200 src="/inner"></iframe>' if framed else ''
    return f"""<!doctype html><meta charset=utf-8><title>probe</title><body>
<p data-name="content">Words of the page</p>
{frame}<section>{block('beside', 'class="BesideAd"')}<img src="/own.png"></section>
{''.join(block(*each) for each in ADVERTS.items())}
<script>
const shown = root => Object.fromEntries([...root.querySelectorAll('[data-name]')].map(
  each => [each.dataset.name, getComputedStyle(each).display !== 'none']));
function late() {{
  const added = document.createElement('div');
  added.innerHTML = `{block('late', 'class="LateAd"')}`;
  document.body.append(added.firstChild);
}}
</script>"""


@contextmanager
def site_server():
    asked = []

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            host = self.headers['Host'].partition(':')[0]
            asked.append((host, self.path))
            port = self.server.server_port
            body = ('<!doctype html>advert' if host == ADS else
                    page(port, framed=not self.path.startswith('/inner'))).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'text/html')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *_args):
            pass

    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    server.daemon_threads = True
    server.handle_error = lambda *_args: None
    thread = threading.Thread(target=server.serve_forever)
    thread.start()
    try:
        yield server.server_port, asked
    finally:
        server.shutdown()
        thread.join()
        server.server_close()


def data_directory(root):
    """The lists of the repository's fixture with the rules of this probe."""
    data = root / 'lists-for-probe'
    shutil.copytree(DATA, data)
    text, = (data / 'lists/components').glob('*/list.txt')
    text.write_text(RULES)
    (data / 'lists/local-data/1/debounce.json').write_text(json.dumps(DEBOUNCE))
    return data


def ask(app, view, code):
    after = len(app.events)
    app.send('script', view, code=f"console.log('answer ' + JSON.stringify({code}))")
    row = app.wait('console', view, lambda row: row['text'].startswith('answer '), after)
    return json.loads(row['text'][len('answer '):])


def until(check, why):
    deadline = time.monotonic() + WAIT
    while not check():
        assert time.monotonic() < deadline, why
        time.sleep(0.05)


def shown(app, view, names, limit=WAIT):
    """The adverts that stay visible in the page and in its own frame. Class names are asked for after the page
    has begun, so this gives the answer time; whatever is lost stays lost."""
    deadline = time.monotonic() + limit
    while True:
        page_, inner = ask(app, view, "[shown(document), shown(document.querySelector('#inner').contentDocument)]")
        assert page_['content'] and inner['content'], ('the page itself is hidden', page_, inner)
        left = [name for name in names if page_.get(name, True)] + [
            'inner ' + name for name in names if name != 'late' and inner.get(name, True)]
        if not left or time.monotonic() > deadline:
            return left
        time.sleep(0.1)


def visit(app, view, url, after=None):
    after = len(app.events) if after is None else after
    app.send('load', view, url=url)
    app.wait('loaded', view, lambda row: row['url'] == url and row['status'] == 200, after)


def lists_ready(app, port):
    """The lists are read once per context. That a request is blocked shows it, without any hiding rule."""
    app.send('view', 'warm', context='context', url=f'http://{SITE}:{port}/warm', folder='/nowhere')
    app.wait('loaded', 'warm')
    deadline = time.monotonic() + WAIT
    count = 0
    while True:
        count += 1
        after = len(app.events)
        app.send('script', 'warm', code=f"fetch('http://{ADS}:{port}/x/blocked?{count}', {{mode: 'no-cors'}}).then("
                 f"() => console.log('ready {count} no'), () => console.log('ready {count} yes'))")
        row = app.wait('console', 'warm', lambda row: row['text'].startswith(f'ready {count} '), after)
        if row['text'].endswith('yes'):
            return
        assert time.monotonic() < deadline, 'the lists never came into effect'
        time.sleep(0.2)


@contextmanager
def held_back(path):
    """Whoever opens the file waits until the block ends, and then reads all of it. Yields whether somebody waits."""
    signal.signal(signal.SIGIO, signal.SIG_IGN)  # The kernel's way to say so.
    held = os.open(path, os.O_RDONLY)
    try:
        fcntl.fcntl(held, fcntl.F_SETLEASE, fcntl.F_WRLCK)
        yield lambda: fcntl.fcntl(held, fcntl.F_GETLEASE) != fcntl.F_WRLCK
    finally:
        os.close(held)


def early_page(mode, root, start, port, asked, data):
    """The app opens a page at once, long before the lists are read. Nothing leaves the browser until then,
    and the page is as clean as every later one."""
    text, = (data / 'lists/components').glob('*/list.txt')
    with held_back(text) as awaited:
        app = start()
        app.ask('context', 'context', 'context', mode=mode, path=str(root / 'profile'))
        app.send('view', 'view', context='context', url=f'http://{SITE}:{port}/first', folder='/nowhere')
        until(awaited, 'nobody reads the lists')
        with suppress(Missing):  # Time enough for a page that does not wait.
            raise AssertionError(app.wait('loaded', 'view', limit=4))
        assert not asked, asked
    app.wait('loaded', 'view')
    app.send('script', 'view', code=f"fetch('http://{ADS}:{port}/x/blocked', {{mode: 'no-cors'}}).then("
             "() => console.log('fetched'), () => console.log('blocked'))")
    row = app.wait('console', 'view', lambda row: row['text'] in ('fetched', 'blocked'))
    assert row['text'] == 'blocked', row
    left = shown(app, 'view', list(ADVERTS))
    assert not left, left
    app.quit()


BROKEN = {
    'no list': lambda lists: next(lists.glob('components/*/list.txt')).unlink(),
    'no catalog': lambda lists: (lists / 'catalog/list_catalog.json').unlink(),
    'broken catalog': lambda lists: (lists / 'catalog/list_catalog.json').write_text('[{'),
    'empty catalog': lambda lists: (lists / 'catalog/list_catalog.json').write_text('[]'),
    'no resources': lambda lists: (lists / 'resources/resources.json').unlink(),
    'nothing': shutil.rmtree,
}


def broken_lists(mode, root, start, port, asked, data):
    """Lists that are missing or damaged block nothing, and no page waits for them forever."""
    good = root / 'good'
    shutil.copytree(data / 'lists', good)
    for name, damage in BROKEN.items():
        shutil.rmtree(data / 'lists', ignore_errors=True)
        shutil.copytree(good, data / 'lists')
        damage(data / 'lists')
        app = start()
        app.ask('context', 'context', 'context', mode=mode, path=str(root / f'profile {name}'))
        after = len(asked)
        app.send('view', 'view', context='context', url=f'http://{SITE}:{port}/first', folder='/nowhere')
        try:
            app.wait('loaded', 'view')  # Not before its frames, which a list could have blocked.
        except Missing:
            raise AssertionError(f'{name}: the page waits forever') from None
        assert [each for each in asked[after:] if each[0] == ADS], name
        app.quit()


def judge(case, mode, root, app, port, asked, restart):
    app.ask('context', 'context', 'context', mode=mode, path=str(root / 'profile'))
    lists_ready(app, port)
    here, there = (f'http://{name}:{port}' for name in (SITE, OTHER))
    everything = [*ADVERTS, 'late']
    app.send('view', 'view', context='context', url=f'{here}/first', folder='/nowhere')
    app.wait('loaded', 'view')
    result = {}

    def look(name):
        app.send('script', 'view', code='late()')
        result[name] = shown(app, 'view', everything, limit=5)
    if case == 'adverts':
        look('first page')
        visit(app, 'view', f'{here}/second')
        look('second page')
        visit(app, 'view', f'{there}/other')
        look('other site')
        assert not any(result.values()), {name: left for name, left in result.items() if left}
    elif case == 'mode':
        beside = "getComputedStyle(document.querySelector('.BesideAd')).display !== 'none'"

        def protection():
            after = len(app.events)
            app.send('protection', 'context', url=here)
            return app.wait('protection', 'context', after=after)['adblock']

        def choose(mode, name, ok=True):
            assert app.ask('adblock-mode', 'context', 'adblock-mode', check=False, mode=mode)['ok'] is ok
            visit(app, 'view', f'{here}/{name}')
        deadline = time.monotonic() + WAIT
        while not ask(app, 'view', beside):  # The site's own picture follows it.
            assert time.monotonic() < deadline, 'the standard mode is another one now'
            time.sleep(0.1)
        assert protection() == STANDARD
        choose(AGGRESSIVE, 'aggressive')
        app.send('script', 'view', code='late()')
        assert not shown(app, 'view', [*everything, 'beside']) and protection() == AGGRESSIVE
        time.sleep(4)  # Brave decides at the latest 2.5 seconds after it began to look.
        assert not shown(app, 'view', [*everything, 'beside'], limit=0)
        choose(3, 'no-mode', ok=False)
        choose(ALLOW, 'allow')
        time.sleep(4)
        assert protection() == ALLOW and shown(app, 'view', [*ADVERTS, 'beside'], limit=0) == [
            *ADVERTS, 'beside', *('inner ' + name for name in [*ADVERTS, 'beside'])]
        choose(AGGRESSIVE, 'again')
        if mode == 'encrypted':  # The profile keeps it.
            app.quit()
            app = restart()
            app.ask('context', 'context', 'context', mode=mode, path=str(root / 'profile'))
            app.send('view', 'view', context='context', url=f'{here}/first', folder='/nowhere')
            app.wait('loaded', 'view')
            assert protection() == AGGRESSIVE
        assert not shown(app, 'view', [*ADVERTS, 'beside'])
    else:
        after = len(app.events)
        target = f'http://{TARGET}:{port}/there'
        app.send('script', 'view', code=f"location.href = 'http://{WRAPPER}:{port}/?url={quote(target, safe='')}'")
        app.wait('loaded', 'view', lambda row: row['url'] == target, after)
        result['asked the wrapper'] = [each for each in asked if each[0] == WRAPPER]
        assert not result['asked the wrapper'], result
    app.quit()
    return result


STARTS = {'early-page': early_page, 'broken-lists': broken_lists}  # They start the app themselves.
CASES = ('adverts', 'mode', 'redirect', *(name + cache for name in STARTS for cache in ('', '-uncached')))


def run_case(context, mode, case):
    evidence = context['evidence'] / f'{case}-{mode}'
    evidence.mkdir(parents=True)
    root = Path(tempfile.mkdtemp(prefix='fp-', dir=temp_path(WORK)))
    row, app = dict(case=case, mode=mode), None
    try:
        data = data_directory(root)
        with site_server() as (port, asked):
            def start():
                nonlocal app
                # An app can switch off the copy of the lists that the engine keeps in a profile.
                switches = ['--disable-features=AdblockDATCache'] if case.endswith('-uncached') else []
                app = App(context['binary'], context['library'], root,
                          switches=[f'--alloy-data-dir={data}', *switches])
                return app
            run = STARTS.get(case.removesuffix('-uncached'))
            row.update(pass_=True, detail=run(mode, root, start, port, asked, data) if run
                       else judge(case, mode, root, start(), port, asked, start))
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
    print('PASS' if row['pass_'] else 'FAIL', case, mode,
          '' if row['pass_'] else ' | '.join([row['error'][:400], *row['stack'][:4]]), flush=True)
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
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
        library = args.sdk.resolve() / 'lib'
        compile_with_sdk(source, library / 'alloy_filter_page_probe', args.sdk.resolve(), evidence)
    else:
        library = args.out.resolve()
        validate_output(WORK, library, REPO)
        compile_consumer(source, library / 'alloy_filter_page_probe', library, evidence)
    context = dict(binary=library / 'alloy_filter_page_probe', library=library, evidence=evidence)
    rows = [run_case(context, mode, case) for case in args.case or CASES for mode in args.mode or MODES]
    (evidence / 'results.json').write_text(json.dumps(rows, indent=1) + '\n')
    failed = [row for row in rows if not row['pass_']]
    print(f'{len(rows) - len(failed)} passed, {len(failed)} failed', flush=True)
    if failed:
        return 1
    print('FILTER_PAGES_PASS', flush=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
