# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Real-guest scenarios for history, reload, stop and navigation state."""
import http.server
import socket
import threading
import time

from .session import OwnedProcesses, RENDERER_CRASH_ABORT, kill_renderers

ABORTED = -3
REFUSED = -102
# Chromium reloads an error page this long after it was shown, then less often.
FIRST_RELOAD_SECONDS = 1


class View:
    """One guest view, driven only through the public SDK."""

    def __init__(self, client, fixtures):
        self.client = client
        self.fixtures = fixtures
        after = len(client.events)
        client.send('create guest -')
        self.id = client.wait('guest', 'view-ready', after=after)['view']

    def events(self, *kinds):
        return [row for row in self.client.events
                if row['name'] == 'guest' and row['event'] in kinds and row.get('view') == self.id]

    def wait(self, event, predicate=lambda row: True, after=0):
        return self.client.wait('guest', event, lambda row: row['view'] == self.id and predicate(row),
                                after=after)

    def queue(self, command, count=1):
        """Send one command and return the request IDs it was given."""
        after = len(self.client.events)
        self.client.send(command)
        requests = []
        while len(requests) < count:
            row = self.wait('navigate-queued', lambda row: row['request'] not in requests, after)
            assert row['ok'] and row['request'] > max(requests, default=0), row
            requests.append(row['request'])
        return requests

    def navigate(self, path):
        return self.queue(f'navigate guest {self.id} {self.fixtures.base}{path}')[0]

    def control(self, *actions):
        return self.queue(f'control guest {self.id} {" ".join(actions)}', len(actions))

    def stop(self):
        after = len(self.client.events)
        self.client.send(f'control guest {self.id} stop')
        self.wait('stop-called', after=after)

    def outcome(self, request, status):
        row = self.wait('load', lambda row: row['request'] == request)
        assert row['status'] == status, row
        return row

    def title(self, title, document=None):
        return self.wait('title', lambda row: row['title'] == title and
                         document in (None, row['document']))

    def shows(self, title, document):
        """Wait until the latest title the app received is this one."""
        return self.wait('title', lambda row: row is self.events('title')[-1] and
                         (row['title'], row['document']) == (title, document))

    def load(self, path, title):
        loaded = self.outcome(self.navigate(path), page_status(path))
        self.title(title, loaded['document'])
        return loaded

    def settled(self, path, back, forward, follows=None):
        """Wait until the latest reported state is this one, and nothing is loading."""
        expected = dict(url=self.fixtures.base + path, back=back, forward=forward, loading=False)

        def current(row):
            return (row is self.events('navigation-state')[-1] and
                    all(row[key] == value for key, value in expected.items()))
        row = self.wait('navigation-state', current)
        if follows is not None:
            assert_order(self.client.events, follows, row)
        return row

    def click(self, document):
        """A real click, which is what makes script-added history reachable."""
        shown = self.wait('picture', lambda row: row['document'] == document)
        after = len(self.client.events)
        self.client.send(f'click guest {self.id} {document} {shown["generation"]} 320 400')
        queued = self.client.wait('guest', 'click-queued', after=after)
        receipt = self.wait('interaction', lambda row: row['id'] == queued['id'], after)
        assert receipt['outcome'] == 'accepted', receipt

    def start_pictures(self):
        after = len(self.client.events)
        self.client.send(f'stream guest {self.id}')
        assert self.client.wait('guest', 'stream-queued', after=after)['ok']


def page_status(path):
    return 203 if path.startswith('/fresh/') else 200


def position(events, row):
    return next(index for index, value in enumerate(events) if value is row)


def assert_order(events, *rows):
    positions = [position(events, row) for row in rows]
    assert positions == sorted(positions), rows


def assert_exactly_once(events):
    """Every accepted request ID completes once, and no other ID is reported."""
    accepted = [(row['view'], row['request']) for row in events
                if row['event'] == 'navigate-queued' and row['ok']]
    completed = [(row['view'], row['request']) for row in events
                 if row['event'] == 'load' and row['request']]
    assert len(set(accepted)) == len(accepted), accepted
    assert sorted(completed) == sorted(accepted), (sorted(accepted), sorted(completed))
    return len(accepted)


def assert_state_follows_ready(events):
    """No state precedes its view, and unchanged states are not repeated."""
    ready, latest = set(), {}
    for row in events:
        if row['event'] == 'view-ready':
            ready.add(row['view'])
        elif row['event'] == 'navigation-state':
            assert row['view'] in ready, row
            state = [row[key] for key in ('url', 'back', 'forward', 'loading')]
            assert latest.get(row['view']) != state, row
            latest[row['view']] = state
    assert ready == set(latest), (ready, latest)


def back_and_forward(view):
    first = view.load('/fresh/BACK_A', 'BACK_A')
    second = view.load('/fresh/BACK_B', 'BACK_B')
    view.settled('/fresh/BACK_B', True, False, second)
    back = view.outcome(view.control('back')[0], 203)
    view.title('BACK_A', back['document'])
    view.settled('/fresh/BACK_A', False, True, back)
    forward = view.outcome(view.control('forward')[0], 203)
    view.title('BACK_B', forward['document'])
    view.settled('/fresh/BACK_B', True, False, forward)
    documents = [row['document'] for row in (first, second, back, forward)]
    assert documents == sorted(set(documents)), documents
    assert view.fixtures.count('/fresh/BACK_A') == view.fixtures.count('/fresh/BACK_B') == 2


def two_quick_backs(view):
    for name in ('QUICK_A', 'QUICK_B', 'QUICK_C'):
        view.load('/title/' + name, name)
    first, second = view.control('back', 'back')
    landed = view.outcome(second, 200)
    view.title('QUICK_A', landed['document'])
    view.settled('/title/QUICK_A', False, True, landed)
    earlier = view.wait('load', lambda row: row['request'] == first)
    # The first may still load before the second replaces it.
    assert earlier['status'] in (ABORTED, 200), earlier
    assert_order(view.client.events, earlier, landed)


def no_history(view):
    for action in ('back', 'forward', 'reload'):
        assert view.outcome(view.control(action)[0], ABORTED)['document'] == 0
    loaded = view.load('/title/ONLY', 'ONLY')
    view.settled('/title/ONLY', False, False, loaded)
    for action in ('back', 'forward'):
        assert view.outcome(view.control(action)[0], ABORTED)['document'] == 0
    view.settled('/title/ONLY', False, False)


def cached_restore(view):
    view.load('/history/CACHED_A', 'CACHED_A')
    second = view.load('/history/CACHED_B', 'CACHED_B')
    restored = view.outcome(view.control('back')[0], 200)
    assert restored['document'] > second['document'], restored
    title = view.title('CACHED_A', restored['document'])
    assert_order(view.client.events, title, restored)
    view.title('RESTORED_CACHED_A', restored['document'])
    view.settled('/history/CACHED_A', False, True, restored)
    # The page came back from memory: no second request, and no DidFinishLoad.
    assert view.fixtures.count('/history/CACHED_A') == 1
    forward = view.outcome(view.control('forward')[0], 200)
    view.title('RESTORED_CACHED_B', forward['document'])
    view.settled('/history/CACHED_B', True, False, forward)
    assert view.fixtures.count('/history/CACHED_B') == 1


def same_document(view):
    loaded = view.load('/title/HASH', 'HASH')
    for request, path, back in ((view.navigate('/title/HASH#part'), '/title/HASH#part', True),
                                (None, '/title/HASH', False)):
        request = request or view.control('back')[0]
        moved = view.outcome(request, 0)
        assert moved['document'] == loaded['document'], moved
        view.settled(path, back, not back, moved)
    assert view.fixtures.count('/title/HASH') == 1


def same_document_title(view):
    """Going back restores the entry's title, which Chromium does not report."""
    document = view.load('/hash-page', 'HASH_TOP')['document']
    view.outcome(view.navigate('/hash-page#part'), 0)
    view.shows('HASH_PART', document)
    page = view.fixtures.hold('/page-title/2/HASH_TOP')
    view.outcome(view.control('back')[0], 0)
    assert page.reached.wait(30), 'The page did not report its title'
    page.release.set()
    view.shows('HASH_TOP', document)


def subframe_only(view):
    view.start_pictures()
    loaded = view.load('/frame-page', 'FRAME_ONE')
    view.click(loaded['document'])
    view.shows('FRAME_TWO', loaded['document'])
    view.settled('/frame-page', True, False, loaded)
    page = view.fixtures.hold('/page-title/3/FRAME_ONE')
    back = view.outcome(view.control('back')[0], 0)
    assert back['document'] == loaded['document'], back
    assert page.reached.wait(30), 'The page did not report its title'
    page.release.set()
    view.shows('FRAME_ONE', loaded['document'])
    view.settled('/frame-page', False, True, back)
    assert view.fixtures.count('/frame-page') == 1


def script_history(view):
    """Chromium skips entries a page added by itself until the user interacts."""
    view.start_pictures()
    loaded = view.load('/push-page', 'PUSH_PENDING')
    view.title('PUSHED', loaded['document'])
    view.settled('/push-page#pushed', False, False)
    view.click(loaded['document'])
    view.title('CLICKED', loaded['document'])
    view.settled('/push-page#pushed', True, False)


def reloads(view):
    page, asset = '/history/RELOAD', '/asset/RELOAD.js'
    documents = [view.load(page, 'RELOAD')['document']]
    assert (view.fixtures.count(page), view.fixtures.count(asset)) == (1, 1)
    for action, requests in (('reload', (2, 1)), ('reload-ignore-cache', (3, 2))):
        loaded = view.outcome(view.control(action)[0], 200)
        documents.append(loaded['document'])
        view.settled(page, False, False, loaded)
        assert (view.fixtures.count(page), view.fixtures.count(asset)) == requests, action
    assert documents == sorted(set(documents)), documents


def post_reload_refused(view):
    view.navigate('/post-form')
    result = view.title('POST_RESULT')
    view.wait('load', lambda row: row['document'] == result['document'] and row['status'] == 200)
    for action in ('reload', 'reload-ignore-cache'):
        assert view.outcome(view.control(action)[0], ABORTED)['document'] == 0
    assert view.fixtures.count('/post-result', 'POST') == 1
    assert view.fixtures.count('/post-result') == 0
    view.load('/title/AFTER_POST', 'AFTER_POST')


def stop_slow_response(view):
    view.load('/title/BEFORE_STOP', 'BEFORE_STOP')
    gate = view.fixtures.hold('/title/HELD')
    request = view.navigate('/title/HELD')
    assert gate.reached.wait(30), 'The held request did not reach the server'
    view.wait('navigation-state', lambda row: row['loading'] and row['url'].endswith('/BEFORE_STOP'))
    view.stop()
    stopped = view.outcome(request, ABORTED)
    view.settled('/title/BEFORE_STOP', False, False, stopped)
    gate.release.set()
    view.stop()  # Nothing is loading, so nothing completes.
    view.load('/title/AFTER_STOP', 'AFTER_STOP')


def stop_slow_body(view):
    gate = view.fixtures.hold('/slow-body/one')
    request = view.navigate('/slow-body/one')
    page = view.title('SLOW_BODY')
    view.stop()
    stopped = view.outcome(request, ABORTED)
    assert stopped['document'] == page['document'], (stopped, page)
    view.settled('/slow-body/one', False, False, stopped)
    gate.release.set()


def page_stops_itself(view):
    gate = view.fixtures.hold('/stop-self/one')
    stopped = view.outcome(view.navigate('/stop-self/one'), ABORTED)
    view.title('STOP_SELF', stopped['document'])
    view.settled('/stop-self/one', False, False, stopped)
    gate.release.set()


def only_outcome(view, request, status):
    """The outcome of |request|, and no second one for its page after a while."""
    row = view.outcome(request, status)
    time.sleep(1)
    view.load('/title/AFTER', 'AFTER')
    again = [other for other in view.events('load') if other is not row and
             (other['request'] == request or other['document'] == row['document'] != 0)]
    assert not again, (row, again)
    return row


def media_files(view):
    """A link straight to a video or a sound shows a page with a player."""
    view.start_pictures()
    for name in ('film.webm', 'film.mp4', 'sound.mp3'):
        for ranges in ('', '&ranges'):
            path = f'/media/{name}?{ranges}'
            loaded = view.outcome(view.navigate(path), 200)
            assert loaded['document'] > 0, loaded
            view.wait('navigation-state', lambda row: row['url'].endswith(path) and not row['loading'])
            view.wait('picture', lambda row: row['document'] == loaded['document'])
            # Once for the page, and at least once for the player.
            assert view.fixtures.count(path) >= 2, path
            time.sleep(1)
            assert [row['status'] for row in view.events('load') if row['document'] == loaded['document']] == [200]


def media_downloads(view):
    view.load('/title/BEFORE', 'BEFORE')
    for name in ('film.webm', 'film.mp4', 'sound.mp3'):
        only_outcome(view, view.navigate(f'/media/{name}?attachment'), ABORTED)
        assert not any(name in row['url'] for row in view.events('navigation-state'))


def media_that_the_server_refuses(view):
    for name in ('film.webm', 'sound.mp3'):
        only_outcome(view, view.navigate(f'/media/{name}?status=404'), 404)


def media_of_other_kinds(view):
    """A picture is a page. A guest has no viewer for a PDF, so that is a download."""
    only_outcome(view, view.navigate('/media/picture.png?'), 200)
    only_outcome(view, view.navigate('/media/paper.pdf?'), ABORTED)


def media_in_a_frame(view):
    loaded = view.load('/media-frame', 'MEDIA_FRAME')
    time.sleep(1)
    assert [row for row in view.events('load') if row['document'] == loaded['document']] == [loaded]


def held_player(view, name='film.webm'):
    gate = view.fixtures.hold('/media/' + name)
    request = view.navigate(f'/media/{name}?player=hold')
    assert gate.reached.wait(30), 'The player did not ask for its file'
    return request, gate


def media_stopped(view):
    request, gate = held_player(view)
    view.stop()
    only_outcome(view, request, ABORTED)
    gate.release.set()


def media_left(view):
    """A new page while the player waits for its file."""
    request, gate = held_player(view)
    view.load('/title/LEFT', 'LEFT')
    only_outcome(view, request, ABORTED)
    gate.release.set()


def media_whose_player_waits(view):
    """The page is there. Its player shows that nothing comes, and does not keep the load open for ever."""
    request, gate = held_player(view)
    only_outcome(view, request, 200)
    gate.release.set()


def media_whose_connection_breaks(view):
    """The page is there, as one whose picture does not come."""
    only_outcome(view, view.navigate('/media/film.webm?player=break'), 200)


def media_in_the_history(view):
    view.load('/fresh/MEDIA_A', 'MEDIA_A')
    path = '/media/film.webm?ranges'
    documents = [view.outcome(view.navigate(path), 200)['document']]
    view.settled(path, True, False)
    view.outcome(view.control('back')[0], 203)
    view.settled('/fresh/MEDIA_A', False, True)
    for action in ('forward', 'reload', 'reload-ignore-cache'):
        documents.append(view.outcome(view.control(action)[0], 200)['document'])
        view.settled(path, True, False)
    assert documents == sorted(set(documents)), documents


class RefusingAddress:
    """An address that refuses connections until serve() is called."""

    def __init__(self):
        self.requests = []
        self.requested = threading.Event()
        self.server = None
        self.socket = socket.socket()
        self.socket.bind(('127.0.0.1', 0))
        self.url = f'http://127.0.0.1:{self.socket.getsockname()[1]}/refused'

    def serve(self):
        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_GET(self):
                outer.requests.append(self.path)
                outer.requested.set()
                body = b'<!doctype html><title>NOW_SERVED</title>'
                self.send_response(200)
                self.send_header('Content-Type', 'text/html')
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body)

        self.server = http.server.ThreadingHTTPServer(
            self.socket.getsockname(), Handler, bind_and_activate=False)
        self.server.socket.close()
        self.server.socket = self.socket
        self.server.server_activate()
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def __enter__(self):
        return self

    def __exit__(self, *error):
        if self.server is not None:
            self.server.shutdown()
        self.socket.close()


def show_refused(view, address):
    shown = view.outcome(view.queue(f'navigate guest {view.id} {address.url}')[0], REFUSED)
    assert shown['document'] > 0, shown
    return shown


def error_page_stays(view):
    """Nothing but the app loads an address again, also when it would work now."""
    with RefusingAddress() as address:
        show_refused(view, address)
        address.serve()
        assert not address.requested.wait(10 * FIRST_RELOAD_SECONDS), address.requests
        loaded = view.outcome(view.control('reload')[0], 200)
        view.title('NOW_SERVED', loaded['document'])
        # A served page may also ask for its icon.
        assert address.requests.count('/refused') == 1, address.requests


def navigate_while_error_page_would_reload(view):
    """Every navigation from an error page starts, whenever it is sent."""
    with RefusingAddress() as address:
        for step in range(40):
            show_refused(view, address)
            # Sweep the milliseconds around the moment of the reload.
            time.sleep(FIRST_RELOAD_SECONDS - 0.03 + step * 0.0015)
            view.load(f'/title/AFTER_ERROR_{step}', f'AFTER_ERROR_{step}')


def crash_while_held(view, path, start):
    """Kill the page's renderer and the request's own before the response."""
    gate = view.fixtures.hold(path)
    request = start()
    assert gate.reached.wait(30), 'The held navigation did not reach the server'
    processes = OwnedProcesses(view.client.process.pid, view.client.out)
    try:
        kill_renderers(zip(processes.members, processes.handles))
    finally:
        processes.close()
    view.outcome(request, RENDERER_CRASH_ABORT)
    gate.release.set()
    view.load('/title/AFTER_CRASH', 'AFTER_CRASH')


def crash_during_back(view):
    view.load('/fresh/CRASH_A', 'CRASH_A')
    view.load('/fresh/CRASH_B', 'CRASH_B')
    crash_while_held(view, '/fresh/CRASH_A', lambda: view.control('back')[0])


def crash_during_navigate(view):
    view.load('/fresh/CRASH_C', 'CRASH_C')
    crash_while_held(view, '/fresh/CRASH_D', lambda: view.navigate('/fresh/CRASH_D'))


def close_with_pending(view):
    view.load('/fresh/CLOSE_A', 'CLOSE_A')
    view.load('/fresh/CLOSE_B', 'CLOSE_B')
    gate = view.fixtures.hold('/fresh/CLOSE_A')
    request = view.control('back')[0]
    assert gate.reached.wait(30), 'The held back navigation did not reach the server'
    view.client.send('close guest')
    view.client.closed()
    assert_order(view.client.events, view.outcome(request, ABORTED), view.wait('view-closed'))
    gate.release.set()


# Killing renderers ends every view's page and closing ends the session, so
# those come last.
SCENARIOS = (back_and_forward, two_quick_backs, no_history, cached_restore, same_document,
             same_document_title, subframe_only, script_history, reloads, post_reload_refused,
             stop_slow_response, stop_slow_body, page_stops_itself, media_files, media_downloads,
             media_that_the_server_refuses, media_of_other_kinds, media_in_a_frame, media_stopped, media_left,
             media_whose_player_waits, media_whose_connection_breaks, media_in_the_history, error_page_stays,
             navigate_while_error_page_would_reload, crash_during_back,
             crash_during_navigate, close_with_pending)


def run_scenarios(client, fixtures, scenarios=SCENARIOS):
    rows = []
    for scenario in scenarios:
        after = len(client.events)
        view = View(client, fixtures)
        scenario(view)
        rows.append(dict(case=scenario.__name__.replace('_', '-'), view=view.id,
                         outcomes=[row for row in client.events[after:]
                                   if row['event'] == 'load' and row['view'] == view.id]))
    return rows
