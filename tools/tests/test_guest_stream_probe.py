# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from contextlib import nullcontext
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import guest_stream_probe as probe


class BufferedSeatTests(unittest.TestCase):
    def retire(self, client, observed_id):
        buffered = Mock(side_effect=[0, 512])

        def stopped(_client, _out, *, with_receiver=False):
            return nullcontext((buffered, 42, 100) if with_receiver else buffered)

        replies = {
            'seat press 10 20': {'id': 9},
            'seat buffered 42 100 9': {'id': observed_id},
            'seat retire': {'id': 0},
        }
        client.command.side_effect = lambda text, *_: replies[text]
        with patch.object(probe, 'stopped_control', side_effect=stopped):
            return probe.retire_buffered_press(client, Path('out'), 10, 20)

    def test_motion_occupancy_or_wrong_button_id_cannot_advance_retirement(self):
        for observed_id in (0, 8):
            with self.subTest(observed_id=observed_id):
                client = Mock()
                with self.assertRaisesRegex(AssertionError, 'exact seat button'):
                    self.retire(client, observed_id)
                self.assertNotIn('seat retire', [call.args[0] for call in client.command.call_args_list])

    def test_exact_buffered_button_advances_retirement(self):
        client = Mock()
        self.assertEqual(self.retire(client, 9), 9)
        self.assertEqual([call.args for call in client.command.call_args_list], [
            ('seat press 10 20', 'seat-command'),
            ('seat buffered 42 100 9', 'seat-button-buffered'),
            ('seat retire', 'seat-command'),
        ])


class HeldTouchEpochTests(unittest.TestCase):
    def test_reuses_id_after_the_resized_picture_for_the_same_view_and_document(self):
        client, action, state, switch = Mock(events=[]), Mock(), Mock(), Mock()
        sequence = Mock()
        for name, mock in [('client', client), ('action', action), ('switch', switch), ('state', state)]:
            sequence.attach_mock(mock, name)
        client.command.return_value = {'id': 3}
        client.wait.side_effect = [{'outcome': 'retired', 'dispatch_us': 0}, {}]
        switch.return_value = dict(generation=5, width=540, height=370)
        probe.held_touch_epoch(client, dict(generation=4, width=520, height=360),
                              dict(view=1, document=9),
                              {'rectangles': {'touch': dict(x=350, y=60, width=100)}},
                              action, state, switch)

        self.assertEqual(['action', 'switch', 'client.command', 'client.wait', 'client.wait',
                          'action', 'action', 'state'], [call[0] for call in sequence.mock_calls])
        self.assertIn('app 9 4', client.command.call_args.args[0])
        frame_call = client.wait.call_args_list[1]
        self.assertEqual('frame', frame_call.args[0])
        self.assertEqual(dict(after=0), frame_call.kwargs)
        predicate = frame_call.args[1]
        frame = dict(view=1, document=9, surface=0, generation=5)
        self.assertTrue(predicate(frame))
        for key, value in [('view', 2), ('document', 8), ('surface', 1), ('generation', 4)]:
            self.assertFalse(predicate(dict(frame, **{key: value})))
        self.assertEqual([None, 5, 5], [call.kwargs.get('generation') for call in action.call_args_list])


class WindowOpenTests(unittest.TestCase):
    def test_opens_original_child_then_observes_its_frame_before_close(self):
        client = Mock(events=[{'event': 'frame'}])
        client.wait.side_effect = [
            {'view': 1, 'id': 7, 'gesture': True, 'url': 'http://127.0.0.1/child.html'},
            {'view': 7}, {'view': 7, 'title': 'CHILD:{"token":"original-opener-token"}'},
            {'view': 7, 'width': 384, 'height': 240}]
        action, state = Mock(), Mock()
        probe.window_open_check(client, {'view': 1},
                                {'rectangles': {'window': dict(x=300, y=100, width=80, height=40)}},
                                action, state)
        self.assertEqual([('pointer', 'down 340 120 0 0 1 16'),
                          ('pointer', 'up 340 120 0 0 1 0')],
                         [call.args for call in action.call_args_list])
        self.assertEqual(['window-open', 'view-ready', 'title', 'frame'],
                         [call.args[0] for call in client.wait.call_args_list])
        client.command.assert_called_once()
        self.assertEqual('window 7 attach 256 160 1.5', client.command.call_args.args[0])
        client.send.assert_called_once_with('close-view 7')
        opened, closed = state.call_args_list
        self.assertTrue(opened.args[0]({'originalProxy': True, 'openerToken': True}))
        self.assertFalse(opened.args[0]({'originalProxy': False, 'openerToken': True}))
        self.assertTrue(closed.args[0]({'childClosed': True}))


class WorkerRendererTests(unittest.TestCase):
    def processes(self):
        return Mock(members=[dict(pid=11, role='renderer'),
                             dict(pid=12, role='renderer'),
                             dict(pid=13, role='browser')], handles=[21, 22, 23])

    def test_worker_identifies_primary_not_spare_or_browser(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            for pid, name in ((11, 'DedicatedWorker'), (12, 'CrRendererMain'),
                              (13, 'DedicatedWorker')):
                task = root / str(pid) / 'task' / str(pid)
                task.mkdir(parents=True)
                (task / 'comm').write_text(name + '\n')
            poll = Mock()
            poll.poll.return_value = []
            processes = self.processes()
            with patch.object(probe, 'Path', return_value=root), \
                 patch.object(probe.select, 'poll', return_value=poll):
                self.assertEqual([(processes.members[0], 21)], probe.worker_renderers(processes))
            self.assertEqual(2, poll.register.call_count)

    def test_exited_original_is_not_a_live_worker(self):
        poll = Mock()
        poll.poll.return_value = [(21, 1)]
        with patch.object(probe.select, 'poll', return_value=poll), \
             patch.object(probe, 'Path', side_effect=AssertionError('Exited pid must not be looked up')):
            self.assertEqual([], probe.worker_renderers(self.processes()))

    def test_worker_proves_renderer_identity_after_held_census(self):
        # The transport can begin while the fork still has its zygote title
        # and the renderer's threads have not started. The actual worker
        # must later be observed on this same pinned process.
        processes = Mock(members=[dict(pid=11, role='zygote')], handles=[21])
        poll = Mock()
        poll.poll.return_value = []
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            task = root / '11' / 'task' / '11'
            task.mkdir(parents=True)
            with patch.object(probe, 'Path', return_value=root), \
                 patch.object(probe.select, 'poll', return_value=poll):
                (task / 'comm').write_text('Zygote\n')
                self.assertEqual([], probe.worker_renderers(processes))
                (task / 'comm').write_text('DedicatedWorker\n')
                self.assertEqual([(processes.members[0], 21)], probe.worker_renderers(processes))

    def test_process_without_worker_is_not_admitted(self):
        # Exercise the real proc task path, not only the fixture's fake tree.
        # No renderer identity is inferred from ordering or the command line.
        handle = os.pidfd_open(os.getpid())
        try:
            processes = Mock(members=[dict(pid=os.getpid(), role='renderer')], handles=[handle])
            self.assertEqual([], probe.worker_renderers(processes))
        finally:
            os.close(handle)
