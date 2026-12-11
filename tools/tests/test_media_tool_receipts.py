# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from array import array
from contextlib import redirect_stdout
import io
import json
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import guest_gpu_recovery_probe as gpu_probe
import guest_input_probe as input_probe
import run_interactive_wayland as interactive
import run_reference_hidden as hidden
import run_reference_playback_log as playback
from guest_test_support.cleanup import finalize_receipt, stop_process
from guest_test_support.media.input_checks import check_input


class MediaToolReceiptTests(unittest.TestCase):
    def test_cleanup_reaps_after_timeout_and_saves_after_all_checks(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / 'result.json'
            outcome = {'passed': True}
            trace = mock.Mock()
            child = trace.child
            child.poll.return_value = None
            child.wait.side_effect = [subprocess.TimeoutExpired('weston', 10), -signal.SIGKILL]
            trace.audio.side_effect = OSError('audio close failed')
            trace.reap.return_value = {'passed': True}

            def scratch():
                self.assertFalse(path.exists())
                return {'passed': False, 'leftovers': ['entry']}

            trace.scratch.side_effect = scratch
            finalize_receipt(path, outcome,
                compositor=lambda: stop_process(child, resume=True, timeout=10),
                audio=trace.audio, process_cleanup=trace.reap, scratch_cleanup=trace.scratch)
            self.assertEqual([call[0] for call in trace.mock_calls], [
                'child.poll', 'child.send_signal', 'child.terminate', 'child.wait', 'child.kill',
                'child.wait', 'audio', 'reap', 'scratch'])
            trace.child.send_signal.assert_called_once_with(signal.SIGCONT)
            self.assertEqual(json.loads(path.read_text()), outcome)
            self.assertFalse(outcome['passed'])
            self.assertIn('TimeoutExpired', outcome['cleanup_errors']['compositor'])
            self.assertIn('audio close failed', outcome['cleanup_errors']['audio'])
            self.assertEqual(outcome['scratch_cleanup'], {'passed': False, 'leftovers': ['entry']})

    def test_reported_cleanup_failure_fails_receipt_without_exception(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / 'result.json'
            finalize_receipt(path, {'passed': True}, cleanup=lambda: {'passed': False})
            self.assertEqual(json.loads(path.read_text()), {'passed': False, 'cleanup': {'passed': False}})

    def test_hidden_pass_marker_matches_the_saved_aggregate(self):
        for passed in (False, True):
            with self.subTest(passed=passed), tempfile.TemporaryDirectory() as temporary, \
                 redirect_stdout(io.StringIO()) as output:
                root = Path(temporary)
                outcomes = {'hidden-resumed': {'passed': True}, 'timing-hole': {'passed': passed}}
                result = hidden.finish_run(root, outcomes)
                self.assertEqual(json.loads((root / 'result.json').read_text())['passed'], passed)
                self.assertEqual(result, 0 if passed else 1)
                self.assertEqual('REFERENCE_HIDDEN_RECOVERY_PASS' in output.getvalue(), passed)

    def test_click_samples_must_alternate_in_the_log(self):
        with tempfile.TemporaryDirectory() as temporary:
            log = Path(temporary) / 'consumer.log'
            press = b'GUEST_MEDIA_EVENT {"event":"click-started","thread":1}\n'
            sample = b'GUEST_MEDIA_EVENT {"event":"click-timing","thread":1,"microseconds":1200}\n'
            log.write_bytes(press + press + sample + sample)
            self.assertFalse(interactive.measured_clicks(log, 2))
            log.write_bytes(press + sample + press + sample.rstrip(b'\n'))
            self.assertFalse(interactive.measured_clicks(log, 2))
            log.write_bytes(press + sample + b'unrelated diagnostic\n' + press + sample)
            self.assertTrue(interactive.measured_clicks(log, 2))

    def test_stall_rejects_interior_monitor_loss_but_accepts_capture_edges(self):
        submitted = 32 * 480 - 1  # Actual post-resampler frames, not recorder frames.
        for interior_loss in (False, True):
            with self.subTest(interior_loss=interior_loss), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                evidence = root / 'evidence'

                def prepare(*args, **kwargs):
                    app = evidence / 'app'
                    app.mkdir()
                    pcm = array('f', [0, 0])
                    for marker in range(12, submitted):
                        if not (interior_loss and marker == 120):
                            pcm.extend((.25, .25 + marker / 65536))
                    (app / 'monitor.f32').write_bytes(pcm.tobytes())
                    (app / 'monitor.jsonl').write_text(json.dumps(dict(first_sample=0, frames=len(pcm) // 2)))
                    (app / 'audio.f32').write_bytes(array('f', [.25, .25] * (32 * 480)).tobytes())
                    (app / 'result.json').write_text(json.dumps(dict(source_audio_frames=32 * 480,
                        playback_source_audio_frames=32 * 480, audio_frames=32 * 480, audio_gaps=0,
                        timestamp_gap_frames=0)))
                    (app / 'playback.jsonl').write_text(''.join(json.dumps(dict(sequence=i,
                        before=dict(write_index=(i - 1) * 480 * 8), after=dict(write_index=min(i * 480, submitted) * 8),
                        arrival_us=0, dequeued_us=1, write_started_us=2, write_done_us=3)) + '\n'
                        for i in range(1, 33)))
                    (evidence / 'run.log').write_text(f'PLAYBACK_EVIDENCE_STALL_150MS\nPLAYBACK_NATIVE_PCM {submitted} 3840\n')
                    return mock.Mock(returncode=0)

                within = Path.is_relative_to
                with mock.patch.object(Path, 'is_relative_to', lambda path, work: within(path, root)), \
                     mock.patch.object(sys, 'argv', ['playback', '--binary', str(root / 'binary'),
                         '--injector', str(root / 'injector'), '--evidence', str(evidence)]), \
                     mock.patch.dict(playback.os.environ, TMPDIR='/home/builder/work/tmp'), \
                     mock.patch.object(playback.socket, 'gethostname', return_value='alloy-gm-m4'), \
                     mock.patch.object(playback.ctypes, 'CDLL', return_value=mock.Mock(prctl=lambda *args: 0)), \
                     mock.patch.object(playback, 'AudioService'), mock.patch.object(playback.runner, 'environment', return_value={}), \
                     mock.patch.object(playback.runner, 'cleanup_children', return_value={'passed': True}), \
                     mock.patch.object(playback.subprocess, 'run', side_effect=prepare), redirect_stdout(io.StringIO()):
                    self.assertEqual(playback.main(), int(interior_loss))
                result = json.loads((evidence / 'result.json').read_text())
                self.assertEqual(result['observed_active_frames'], submitted - 12 - interior_loss)

    def test_blur_requires_trusted_repeat_on_the_hold_crossing_blur(self):
        def key(seq, kind, repeat=False, trusted=True):
            return dict(seq=seq, type=kind, target='letters', key='x', code='KeyX',
                        ctrl=False, repeat=repeat, trusted=trusted)

        first = [key(1, 'keydown'), key(2, 'keydown', repeat=True), key(3, 'keyup')]
        second = [key(4, 'keydown')]
        focus = [dict(seq=7, type='window-blur', trusted=True), dict(seq=9, type='window-focus', trusted=True)]
        check = 'repeat-stops-on-blur'
        self.assertIn(check, check_input(first + second + focus, 'us', blur_window=(5, 7)))
        self.assertIn(check, check_input(first + second + [key(5, 'keydown', True, False)] + focus,
                                         'us', blur_window=(5, 7)))
        active = first + second + [key(5, 'keydown', repeat=True)]
        self.assertIn(check, check_input(active + [key(6, 'keyup')] + focus, 'us', blur_window=(6, 7)))
        self.assertNotIn(check, check_input(active + focus, 'us', blur_window=(5, 7)))
        self.assertIn(check, check_input(active + focus + [key(8, 'keydown', repeat=True)],
                                         'us', blur_window=(5, 7)))
        self.assertIn(check, check_input(active + focus, 'us', blur_window=(5, 8)))

    def test_blur_allows_keyboard_retirement_before_dom_blur(self):
        rows = [
            dict(seq=1, type='keydown', code='KeyX', repeat=False),
            dict(seq=2, type='keydown', code='KeyX', repeat=True),
            dict(seq=3, type='keyup', code='KeyX', repeat=False),
            dict(seq=4, type='window-blur'),
            dict(seq=5, type='window-focus'),
        ]
        for row in rows:
            row.update(trusted=True, target='letters', key='x', ctrl=False)
        self.assertNotIn('repeat-stops-on-blur', check_input(rows, 'us', blur_window=(2, 4)))

    def test_repeat_probe_waits_for_the_current_hold_before_blurring(self):
        trace = mock.Mock()
        trace.event.side_effect = [dict(seq=3), dict(seq=4), dict(seq=5), dict(seq=7)]
        env, path, process = [object() for _ in range(3)]
        trace.fixture.events.return_value = [dict(seq=5), dict(seq=6)]
        fixture = trace.fixture
        event_context = fixture, path, process
        with mock.patch.object(input_probe, 'input_event', trace.event), \
             mock.patch.object(input_probe, 'sway_command', trace.sway), \
             mock.patch.object(input_probe.time, 'sleep'):
            self.assertEqual((6, 7), input_probe.check_repeat_blur(trace.seat, env, fixture, path, process, 2))
        self.assertEqual(trace.mock_calls, [
            mock.call.event(*event_context, 2, 'keyup', code='KeyX'),
            mock.call.seat.key(45, 1),
            mock.call.event(*event_context, 3, 'keydown', code='KeyX', repeat=False),
            mock.call.event(*event_context, 4, 'keydown', code='KeyX', repeat=True),
            mock.call.fixture.events(path),
            mock.call.sway(env, 'workspace alloy-input-blur'),
            mock.call.event(*event_context, 6, 'window-blur'),
            mock.call.seat.key(45, 0),
            mock.call.sway(env, 'workspace 1'),
        ])

    def test_gpu_cpu_receipt_classifies_rewritten_title_with_full_executable(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            proc = root / 'proc'
            (proc / '22').mkdir(parents=True)
            (proc / '23').mkdir()
            cgroup = root / 'cgroup'
            cgroup.mkdir()
            (cgroup / 'cpu.stat').write_text('usage_usec 1\n')
            (cgroup / 'cpu.pressure').touch()
            for pid, name in ((22, 'alloy_guest_engine'), (23, 'pulse')):
                exe = root / name
                exe.touch()
                entry = proc / str(pid)
                (entry / 'exe').symlink_to(exe)
                (entry / 'cmdline').write_bytes(bytes(exe) + b' --type=gpu-process\0')
                (entry / 'stat').write_text(f'{pid} ({name}) S' + ' 0' * 20)
            client = mock.Mock()
            client.process.pid, client.audio.process.pid = 22, 23
            stop = mock.Mock()
            stop.is_set.side_effect = [False, True]
            with mock.patch.object(gpu_probe, 'descendants', return_value=[]), \
                 mock.patch.object(gpu_probe, 'Path', side_effect={'/proc': proc, '/sys/fs/cgroup': cgroup}.__getitem__):
                gpu_probe.cpu_receipts(client, root, stop)
            receipt = json.loads((root / 'cpu.jsonl').read_text())
            self.assertEqual({row['pid']: row['role'] for row in receipt['processes']}, {22: 'gpu-process', 23: 'pulse'})
