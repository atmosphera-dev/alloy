# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import importlib.util
import json
import os
import io
import queue
import socket
import ssl
from pathlib import Path
import struct
import subprocess
import sys
import threading
import tempfile
import time
from unittest.mock import Mock, patch
import unittest
from urllib.request import urlopen

TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))
import guest_session_probe as probe
from guest_test_support import navigation
from guest_test_support.fixtures import Fixtures
from guest_test_support.session import (Client, OwnedProcesses, descendants, process_role, kill_renderers,
    navigate_after_crash, assert_navigation_outcomes, RENDERER_CRASH_ABORT)


class GuestProbeTests(unittest.TestCase):
    def test_crash_regression_observes_all_original_renderers_before_returning(self):
        handles = [(dict(pid=11, role='renderer'), 21),
                   (dict(pid=12, role='browser'), 22),
                   (dict(pid=13, role='renderer'), 23)]
        poll = Mock()
        poll.poll.return_value = [(21, 1)]
        with patch('guest_test_support.session.signal.pidfd_send_signal') as kill, \
             patch('guest_test_support.session.select.poll', return_value=poll), \
             patch('guest_test_support.session.time.sleep', side_effect=AssertionError('No crash sleeps')):
            self.assertEqual([handles[0][0], handles[2][0]], kill_renderers(handles))
        self.assertEqual([21, 23], [call.args[0] for call in kill.call_args_list])
        self.assertEqual(2, poll.poll.call_count)

    def test_immediate_crash_does_not_wait_for_exit(self):
        handles = [(dict(pid=11, role='renderer'), 21)]
        with patch('guest_test_support.session.signal.pidfd_send_signal') as kill, \
             patch('guest_test_support.session.select.poll', side_effect=AssertionError('Must race exit')):
            self.assertEqual([handles[0][0]], kill_renderers(handles, False))
        kill.assert_called_once()

    def test_crash_abort_drives_one_new_app_request_after_its_outcome(self):
        client = Mock()
        client.events = []
        aborted = dict(name='guest', event='load', view=1, request=7, document=2,
                       status=RENDERER_CRASH_ABORT, reason='renderer-crash')
        loaded = dict(name='guest', event='load', view=1, request=8, document=3, status=200)
        def wait(name, event, *args, **kwargs):
            if event == 'navigate-queued':
                return dict(request=8 if client.events else 7)
            if event == 'load':
                value = aborted if not client.events else loaded
                client.events.append(value)
                return value
            return dict(title='RECOVERED')
        client.wait.side_effect = wait
        observation = navigate_after_crash(client, 1, 'http://127.0.0.1/title/RECOVERED', 'RECOVERED')
        self.assertEqual([aborted, loaded], observation['outcomes'])
        self.assertEqual(2, client.send.call_count)
        assert_navigation_outcomes(client, observation)
        client.events.append(loaded)
        with self.assertRaises(AssertionError):
            assert_navigation_outcomes(client, observation)

    def test_loaded_crash_race_does_not_request_another_navigation(self):
        client = Mock(events=[])
        loaded = dict(name='guest', event='load', view=1, request=7, document=2, status=200)
        client.wait.side_effect = [dict(request=7), loaded, dict(title='RECOVERED')]
        observation = navigate_after_crash(client, 1, 'http://127.0.0.1/title/RECOVERED', 'RECOVERED')
        self.assertEqual([loaded], observation['outcomes'])
        client.send.assert_called_once()

    def test_generic_cancellation_is_not_misreported_as_a_renderer_crash(self):
        client = Mock(events=[])
        client.wait.side_effect = [dict(request=7), dict(view=1, request=7, document=2, status=-3)]
        with self.assertRaises(AssertionError):
            navigate_after_crash(client, 1, 'http://127.0.0.1/title/RECOVERED', 'RECOVERED')
        client.send.assert_called_once()

    def test_immediate_crash_regression_does_not_accept_silence_after_queue_ack(self):
        client = Mock(events=[])
        client.wait.side_effect = [dict(request=7),
                                   AssertionError('No navigation outcome')]
        with self.assertRaisesRegex(AssertionError, 'No navigation outcome'):
            navigate_after_crash(client, 1, 'http://127.0.0.1/title/RECOVERED', 'RECOVERED')

    def test_idle_tls_peer_does_not_block_requests_or_shutdown(self):
        with tempfile.TemporaryDirectory() as temporary:
            with patch('guest_test_support.fixtures.tracker_https_socket',
                       side_effect=AssertionError('Unit tests must not bind a privileged listener')), \
                 Fixtures(TOOLS.parent, tls_root=Path(temporary) / 'tls') as fixtures:
                idle = socket.create_connection(('127.0.0.1', fixtures.port), timeout=3)
                try:
                    context = ssl.create_default_context(cafile=fixtures.certificate)
                    self.assertIn(b'trackerExecuted=true', urlopen(
                        fixtures.base + '/gtag/js', context=context, timeout=3).read())
                    stopped = threading.Event()
                    def shutdown_fixture():
                        fixtures.server.shutdown()
                        stopped.set()
                    worker = threading.Thread(target=shutdown_fixture, daemon=True)
                    worker.start()
                    # Watchdog only: shutdown must finish while the idle peer
                    # remains open, not within a performance ceiling.
                    self.assertTrue(stopped.wait(timeout=3))
                    worker.join()
                finally:
                    idle.close()

    def exited_client(self, root, code, events):
        client = Client.__new__(Client)
        client.root = root
        client.finished = client.aborted = False
        client.process = Mock()
        client.process.poll.return_value = code
        client.process.wait.return_value = code
        client.process.stdin = io.StringIO()
        client.process.stdout = io.StringIO()
        client.reader = Mock()
        client.reader.is_alive.return_value = False
        client.incoming = queue.Queue()
        client.events = events
        client.log = io.StringIO()
        client.stderr = io.StringIO()
        return client

    def test_already_exited_consumer_is_still_validated_and_collected(self):
        with tempfile.TemporaryDirectory() as temporary:
            client = self.exited_client(Path(temporary), 0, [{'event': 'finished'}])
            client.__exit__(None, None, None)
            self.assertTrue(client.finished)
            self.assertTrue(client.log.closed)
            self.assertTrue((client.root / 'events.json').exists())

    def test_already_exited_failure_cannot_pass_context_cleanup(self):
        with tempfile.TemporaryDirectory() as temporary:
            client = self.exited_client(Path(temporary), 1, [])
            with self.assertRaises(AssertionError):
                client.__exit__(None, None, None)
            self.assertTrue(client.aborted)
            self.assertTrue(client.log.closed)

    def test_finish_failure_aborts_and_preserves_original_exception(self):
        client = Client.__new__(Client)
        client.aborted = False
        client.process = Mock()
        client.process.poll.return_value = None
        original = RuntimeError('shutdown failed')
        client.finish = Mock(side_effect=original)
        client.abort = Mock()
        with self.assertRaises(RuntimeError) as caught:
            client.__exit__(None, None, None)
        self.assertIs(original, caught.exception)
        client.abort.assert_called_once()

    def test_zero_exit_without_finished_event_is_not_success(self):
        with tempfile.TemporaryDirectory() as temporary:
            client = self.exited_client(Path(temporary), 0, [])
            with self.assertRaises(AssertionError):
                client.__exit__(None, None, None)
            self.assertTrue(client.aborted)
            self.assertTrue(client.log.closed)

    def test_prefixed_launcher_uses_injected_owned_cleanup(self):
        with tempfile.TemporaryDirectory() as temporary:
            client = self.exited_client(Path(temporary), None, [])
            client.abort_callback = Mock()
            client.abort()
            client.abort_callback.assert_called_once_with(client.process)
            self.assertTrue(client.aborted)
            self.assertTrue(client.log.closed)

    def test_role_survives_chromium_process_title_rewrite(self):
        for role in ('zygote', 'renderer', 'gpu-process', 'utility'):
            self.assertEqual(role, process_role([b'/engine', b'--type=' + role.encode(), b'']))
            self.assertEqual(role, process_role([b'/engine --type=' + role.encode() + b' --flag', b'']))
        self.assertEqual('browser', process_role([b'/engine', b'']))
        self.assertEqual('supervisor', process_role([b'/host', b'--alloy-supervisor', b'']))

    def test_inherited_zygote_title_requires_positive_native_thread_identity(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            out = root / 'out with spaces'
            out.mkdir()
            engine = out / 'alloy_guest_engine'
            engine.touch()
            proc = root / 'proc'
            for pid, comm, role in ((11, 'DedicatedWorker', 'zygote'),
                                    (12, 'alloy_guest_eng', 'zygote'),
                                    (13, None, 'zygote'),
                                    (14, 'DedicatedWorker', 'utility'),
                                    (15, 'Compositor', 'zygote'),
                                    (16, 'VizCompositorTh', 'zygote'),
                                    (17, 'Chrome_ChildIOT', 'zygote')):
                row = proc / str(pid)
                row.mkdir(parents=True)
                (row / 'exe').symlink_to(engine)
                (row / 'cmdline').write_bytes(os.fsencode(engine) + b' --type=' + role.encode() + b'\0')
                if comm is not None:
                    task = row / 'task' / str(pid + 100)
                    task.mkdir(parents=True)
                    (task / 'comm').write_text(comm + '\n')
            with patch('guest_test_support.session.descendants', return_value=list(range(11, 18))), \
                 patch('guest_test_support.session.Path', return_value=proc), \
                 patch('guest_test_support.session.os.pidfd_open', side_effect=lambda _: os.open('/proc/self', os.O_RDONLY)):
                owned = OwnedProcesses(10, out)
                try:
                    self.assertEqual(['renderer', 'zygote', 'zygote', 'utility',
                                      'renderer', 'gpu-process', 'zygote'],
                                     [p['role'] for p in owned.members])
                finally:
                    owned.close()

    def test_process_walk_includes_worker_thread_children(self):
        ready, release = threading.Event(), threading.Event()
        children = []

        def spawn():
            child = subprocess.Popen([sys.executable, '-c', 'import sys;sys.stdin.read()'],
                                     stdin=subprocess.PIPE)
            children.append(child)
            ready.set()
            release.wait()
            child.stdin.close()
            child.wait(timeout=10)

        worker = threading.Thread(target=spawn)
        worker.start()
        try:
            self.assertTrue(ready.wait(10))
            self.assertIn(children[0].pid, descendants(os.getpid()))
        finally:
            release.set()
            worker.join(timeout=15)

    def test_wire_header_has_no_native_layout_or_fd_identity(self):
        value = probe.frame(1, probe.fields(['a', 'b']))
        header = struct.unpack('!4sHHII16sQQQQQ', value[:72])
        self.assertEqual((b'AGS1', 1, 1, 10, 0), header[:5])
        self.assertEqual((1, 0, 0, 0, 0), header[6:])
        self.assertEqual(b'\0\0\0\x01a\0\0\0\x01b', value[72:])

    def test_mismatch_fixture_can_encode_an_incompatible_version(self):
        value = probe.frame(1, version=2)
        self.assertEqual(2, struct.unpack('!H', value[4:6])[0])

    def test_loopback_smoke_reuses_the_committed_internet_fixture(self):
        with Fixtures(TOOLS.parent) as fixtures:
            self.assertEqual((TOOLS / 'testdata/smoke/index.html').read_bytes(),
                             urlopen(fixtures.base + '/smoke').read())

    def test_held_response_waits_for_its_test_and_only_once(self):
        with Fixtures(TOOLS.parent) as fixtures:
            gate = fixtures.hold('/title/HELD')
            bodies = []
            reader = threading.Thread(
                target=lambda: bodies.append(urlopen(fixtures.base + '/title/HELD').read()))
            reader.start()
            self.assertTrue(gate.reached.wait(10))
            self.assertEqual([], bodies)
            gate.release.set()
            reader.join(10)
            self.assertIn(b'<title>HELD</title>', bodies[0])
            self.assertIn(b'<title>HELD</title>', urlopen(fixtures.base + '/title/HELD').read())
            self.assertEqual(2, fixtures.count('/title/HELD'))

    def test_slow_body_sends_its_title_before_the_rest(self):
        with Fixtures(TOOLS.parent) as fixtures:
            gate = fixtures.hold('/slow-body/one')
            with urlopen(fixtures.base + '/slow-body/one') as response:
                self.assertIn(b'SLOW_BODY', response.read1())
                gate.release.set()
                self.assertEqual(b'<p>end</p>', response.read())

    def test_only_the_latest_title_counts_as_shown(self):
        titles = [dict(name='guest', event='title', view=1, document=2, title=title)
                  for title in ('ONE', 'TWO')]
        client = Mock(events=list(titles))
        client.wait.side_effect = lambda name, event, predicate, after=0: next(
            (row for row in client.events[after:] if predicate(row)), None)
        view = navigation.View.__new__(navigation.View)
        view.client, view.id = client, 1
        self.assertIsNone(view.shows('ONE', 2))
        self.assertIsNone(view.shows('TWO', 3))
        self.assertIs(titles[1], view.shows('TWO', 2))
        client.events.append(dict(titles[0]))
        self.assertIs(client.events[-1], view.shows('ONE', 2))

    def test_a_crashed_request_must_not_look_cancelled(self):
        with Fixtures(TOOLS.parent) as fixtures:
            for status in (navigation.ABORTED, RENDERER_CRASH_ABORT):
                view = Mock(fixtures=fixtures)
                view.outcome = lambda request, expected: self.assertEqual(expected, status)
                start = Mock(side_effect=lambda: fixtures.gates['/title/HELD'].reached.set())
                with patch('guest_test_support.navigation.OwnedProcesses'), \
                     patch('guest_test_support.navigation.kill_renderers') as kill:
                    if status == RENDERER_CRASH_ABORT:
                        navigation.crash_while_held(view, '/title/HELD', start)
                    else:
                        with self.assertRaises(AssertionError):
                            navigation.crash_while_held(view, '/title/HELD', start)
                    kill.assert_called_once()

    def test_page_can_report_its_own_title(self):
        with Fixtures(TOOLS.parent) as fixtures:
            self.assertEqual(b'', urlopen(fixtures.base + '/page-title/1/HASH_TOP').read())
            self.assertEqual(1, fixtures.count('/page-title/1/HASH_TOP'))

    def test_post_is_counted_apart_from_get(self):
        with Fixtures(TOOLS.parent) as fixtures:
            urlopen(fixtures.base + '/post-result', data=b'value=one').read()
            self.assertEqual(1, fixtures.count('/post-result', 'POST'))
            self.assertEqual(0, fixtures.count('/post-result'))

    def test_every_accepted_request_needs_exactly_one_completion(self):
        queued = [dict(event='navigate-queued', view=1, request=request, ok=True) for request in (1, 2)]
        done = [dict(event='load', view=1, request=request) for request in (1, 2)]
        native = dict(event='load', view=1, request=0)
        self.assertEqual(2, navigation.assert_exactly_once(queued + done + [native]))
        for wrong in (done[:1], done + done[:1], done + [dict(event='load', view=1, request=3)]):
            with self.assertRaises(AssertionError):
                navigation.assert_exactly_once(queued + wrong)

    def test_state_must_follow_ready_and_only_report_changes(self):
        ready = dict(event='view-ready', view=1)
        state = dict(event='navigation-state', view=1, url='', back=False, forward=False, loading=False)
        changed = dict(state, loading=True)
        navigation.assert_state_follows_ready([ready, state, changed, state])
        for wrong in ([state, ready], [ready, state, state], [ready]):
            with self.assertRaises(AssertionError):
                navigation.assert_state_follows_ready(wrong)

    def test_unblocked_tracker_counterpart_really_supplies_a_script(self):
        with Fixtures(TOOLS.parent) as fixtures:
            body = urlopen(fixtures.base + '/gtag/js').read()
            self.assertIn(b'trackerExecuted=true', body)
            self.assertEqual('/gtag/js', fixtures.requests[-1]['path'])


if __name__ == '__main__':
    unittest.main()
