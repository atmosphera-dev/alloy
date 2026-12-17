# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from contextlib import ExitStack
import json
import os
from pathlib import Path
import signal
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import ark_media_test as runner
import guest_input_probe as input_probe
import run_interactive_wayland as interactive_probe
from guest_test_support.media.selection_fixture import SelectionFixture


class ReachedInput(Exception):
    pass


class BundleInteractiveHarnessTests(unittest.TestCase):
    def test_selection_delete_cannot_pass_a_held_done_when_release_changes(self):
        fixture = SelectionFixture(Path('/unused/wayland'), 'retire')
        fixture.callback = 7
        done = struct.pack('=III', 7, 12 << 16, 0)
        delete_id = struct.pack('=III', 1, (12 << 16) | 1, 7)
        downstream = mock.Mock()
        self.assertEqual(fixture.filter(False, 7, 0, done, downstream), b'')
        fixture.release.set()  # Release flips after the loop's pre-read flush.
        forwarded = fixture.filter(False, 1, 1, delete_id, downstream)
        if forwarded:
            downstream.sendall(forwarded)
        fixture.release_publication(downstream)
        self.assertEqual(downstream.sendall.call_args_list, [mock.call(done), mock.call(delete_id)])

    def run_harness(self, harness, *, check_gpu, cleanup_timeout=False):
        with tempfile.TemporaryDirectory() as temporary, ExitStack() as stack:
            root = Path(temporary)
            bundle = root / 'bundle'
            (bundle / 'support').mkdir(parents=True)
            # Let the legacy input harness reach Popen in the independent GPU test.
            if check_gpu:
                (bundle / 'results').mkdir()
            state = root / 'state' / 'alloy-guest-test' / 'results'
            state.mkdir(parents=True)
            (state / 'stale-run').mkdir()
            evidence = root / 'evidence'
            runtime = root / 'runtime'
            runtime.mkdir()
            sock = runtime / 'wayland-0'
            process = mock.Mock(poll=lambda: 0)
            cleanup = mock.Mock()
            cleanup.audio.close.return_value = None
            cleanup.http = mock.MagicMock(server_port=1234)
            cleanup.http.__enter__.return_value = cleanup.http
            cleanup.http.shutdown.return_value = cleanup.http.server_close.return_value = None
            cleanup.pointer.close.return_value = None
            cleanup.case.poll.return_value = None
            cleanup.case.wait.side_effect = [subprocess.TimeoutExpired('bundled runner', 30), -signal.SIGKILL]
            cleanup.compositor.poll.return_value = None
            cleanup.compositor.wait.return_value = 0
            checkpoint = mock.Mock(side_effect=ReachedInput)

            def interactive(_bundle, result, *_args, **_kwargs):
                self.assertEqual(result.parent, state)
                (result / 'consumer.log').write_bytes(b'{"event":"window-created"}\n')
                return 0

            def launch(command, *, env, **kwargs):
                if command[0] == 'sway':
                    return cleanup.compositor if cleanup_timeout else process
                self.assertEqual(env['PYTHONPATH'], str(bundle / 'support'))
                self.assertEqual(env['XDG_STATE_HOME'], str(root / 'state'))
                if check_gpu:
                    self.assertIsNone(json.loads(command[3])['gpu'])
                    checkpoint()
                with mock.patch.dict(os.environ, env, clear=True):
                    self.assertEqual(runner.main(command[4:]), 0)
                return cleanup.case if cleanup_timeout else process

            patch = lambda obj, name, **kw: stack.enter_context(mock.patch.object(obj, name, **kw))
            stack.enter_context(mock.patch.dict(os.environ, XDG_STATE_HOME=str(root / 'state'),
                                                TMPDIR='/home/builder/work/tmp'))
            patch(runner.os, 'umask')
            patch(runner, 'wayland_session')
            patch(runner, 'interactive_session', side_effect=interactive)
            if harness is input_probe:
                patch(harness, 'is_build_host', return_value=True)
            else:
                patch(harness.socket, 'gethostname', return_value='alloy-gm-m4')
            cleanup.audio.server = 'unix:private'
            patch(harness, 'AudioService', return_value=cleanup.audio)
            patch(harness.subprocess, 'Popen', side_effect=launch)
            patch(harness.subprocess, 'check_output', return_value=b'[{"name":"alloy_app"}]')
            patch(harness.http.server, 'ThreadingHTTPServer', return_value=cleanup.http)
            patch(harness.threading, 'Thread')
            patch(sys, 'argv', new=[harness.__name__, '--bundle', str(bundle), '--evidence', str(evidence)])
            if harness is input_probe:
                def run_layout(bundle, guest_out, regular, fixture, output, layout, fault):
                    return harness.run_layout_in(bundle, guest_out, regular, fixture, output, layout, runtime, fault)

                patch(harness, 'run_layout', side_effect=run_layout)
                patch(harness, 'Fixture')
                patch(harness, 'NativeClipboard')
                patch(harness, 'VirtualSeat', return_value=mock.MagicMock())
                wait_values = iter([sock, runtime / 'sway-ipc.sock', {'type': 'ready'}])

                def wait(observe, _process):
                    try:
                        return next(wait_values)
                    except StopIteration:
                        self.assertTrue(observe())

                patch(harness, 'wait', side_effect=wait)
                patch(harness.time, 'sleep')
                patch(harness, 'perform', side_effect=checkpoint)
            else:
                is_relative_to = Path.is_relative_to
                patch(Path, 'is_relative_to', new=lambda path, parent: (
                    is_relative_to(path, root) if parent == Path('/home/builder/work/alloy')
                    else is_relative_to(path, parent)))
                patch(harness, 'keep_virtual_pointer', return_value=cleanup.pointer)
                patch(harness.subprocess, 'run')
                patch(harness, 'wait_for', side_effect=[sock, runtime / 'sway-ipc.sock', ReachedInput])

            with self.assertRaises(ReachedInput):
                harness.main()
            if harness is interactive_probe and not check_gpu:
                result = json.loads((evidence / 'result.json').read_text())
                self.assertFalse(result['passed'])
                if cleanup_timeout:
                    self.assertIn('TimeoutExpired', result['cleanup_errors']['bundled_runner'])
                    self.assertEqual([call[0] for call in cleanup.mock_calls if call[0] != 'http.__bool__'], [
                        'case.poll', 'case.send_signal', 'case.wait', 'case.kill', 'case.wait',
                        'http.shutdown', 'http.server_close', 'pointer.close', 'compositor.poll',
                        'compositor.terminate', 'compositor.wait', 'audio.close'])
                else:
                    self.assertNotIn('cleanup_errors', result)
            if not check_gpu:
                self.assertEqual(sorted(p.name for p in bundle.iterdir()), ['support'])

    def test_harnesses_use_the_runner_state_results(self):
        for harness in (input_probe, interactive_probe):
            with self.subTest(harness=harness.__name__):
                self.run_harness(harness, check_gpu=False)

    def test_harness_preflight_declares_cpu_picture_mode(self):
        for harness in (input_probe, interactive_probe):
            with self.subTest(harness=harness.__name__):
                self.run_harness(harness, check_gpu=True)

    def test_interactive_runner_timeout_keeps_cleanup_and_receipt(self):
        self.run_harness(interactive_probe, check_gpu=False, cleanup_timeout=True)
