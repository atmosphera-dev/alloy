# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import guest_media_probe as probe
from guest_test_support.media import client as consumer, generate as fixture


class MediaProbeTest(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))

    def test_consumer_launch_failure_releases_log_and_audio(self):
        for operation in ('log open', 'spawn'):
            with self.subTest(operation=operation):
                calls = mock.Mock()
                calls.audio.server = 'unix:/private/pulse.socket'
                failure = OSError(operation)
                if operation == 'log open':
                    calls.open.side_effect = failure
                else:
                    calls.open.return_value = calls.log
                    calls.spawn.side_effect = failure
                with mock.patch.object(consumer, 'environment', return_value={}), \
                     mock.patch.object(consumer, 'AudioService', return_value=calls.audio), \
                     mock.patch.object(Path, 'open', calls.open), \
                     mock.patch.object(consumer.subprocess, 'Popen', calls.spawn):
                    with self.assertRaisesRegex(OSError, operation):
                        consumer.Client(self.root, self.root, playback=True)
                expected = ['open', 'audio.close'] if operation == 'log open' else [
                    'open', 'spawn', 'log.close', 'audio.close']
                self.assertEqual([call[0] for call in calls.mock_calls], expected)

    def test_forced_consumer_cleanup_failure_still_closes_log_and_audio(self):
        for operation in ('kill', 'wait'):
            with self.subTest(operation=operation):
                calls = mock.Mock()
                timeout = subprocess.TimeoutExpired('consumer', 30)
                calls.process.poll.return_value = None
                calls.process.wait.side_effect = [timeout, timeout]
                if operation == 'kill':
                    calls.process.kill.side_effect = OSError('kill')
                with mock.patch.object(consumer, 'environment', return_value={}), \
                     mock.patch.object(consumer, 'AudioService', return_value=calls.audio), \
                     mock.patch.object(Path, 'open', return_value=calls.log), \
                     mock.patch.object(consumer.subprocess, 'Popen', return_value=calls.process):
                    client = consumer.Client(self.root, self.root, playback=True)
                client.send = calls.send
                with self.assertRaises(OSError if operation == 'kill' else subprocess.TimeoutExpired):
                    client.dispose()
                expected = ['process.poll', 'send', 'process.wait', 'process.kill']
                if operation == 'wait':
                    expected.append('process.wait')
                self.assertEqual([call[0] for call in calls.mock_calls], expected + ['log.close', 'audio.close'])

    def test_pcm_always_stops_fixture_and_persists_receipts_after_client_failure(self):
        for operation in ('construct', 'dispose'):
            with self.subTest(operation=operation):
                calls = mock.Mock()
                calls.construct.return_value = calls.client
                receipt_path = self.root / 'source-receipts.json'
                receipt_path.unlink(missing_ok=True)

                def construct(*args):
                    calls.server.receipts.append({'fixture': 'receipt'})
                    if operation == 'construct':
                        raise RuntimeError(operation)
                    return calls.client

                calls.construct.side_effect = construct
                calls.client.dispose.side_effect = RuntimeError(operation)
                calls.client.wait.return_value = {'media': False}  # Exit work immediately.
                with mock.patch.object(probe, 'generate', return_value=self.root / 'video'), \
                     mock.patch.object(probe.http.server, 'ThreadingHTTPServer', return_value=calls.server), \
                     mock.patch.object(probe.threading, 'Thread', return_value=calls.thread), \
                     mock.patch.object(probe, 'Client', calls.construct):
                    with self.assertRaisesRegex(RuntimeError, operation):
                        probe.pcm(self.root, self.root, 1)
                expected = ['thread.start', 'construct']
                if operation == 'dispose':
                    expected += ['client.wait', 'client.dispose']
                self.assertEqual([call[0] for call in calls.mock_calls], expected + [
                    'server.shutdown', 'thread.join', 'server.server_close'])
                self.assertEqual(json.loads(receipt_path.read_text()), [{'fixture': 'receipt'}])

    def test_interrupted_fixture_generation_can_retry_and_cache_in_place(self):
        for failure in ('ffmpeg', 'ffprobe'):
            with self.subTest(failure=failure):
                root = self.root / failure
                video = root / 'numbered-high-1s.mp4'
                good_probe = json.dumps(dict(streams=[dict(codec_type='video', width=1920, height=1080,
                    profile='High', pix_fmt='yuv420p', avg_frame_rate='60/1', nb_frames='60')]))

                def encode(command, **kwargs):
                    with Path(command[-1]).open('xb') as output:
                        output.write(b'video')
                    if failure == 'ffmpeg' and run.call_count == 1:
                        raise subprocess.CalledProcessError(1, command)

                probe_results = [subprocess.CalledProcessError(1, 'ffprobe'), good_probe] if failure == 'ffprobe' else [good_probe]
                with mock.patch.object(fixture.subprocess, 'run', side_effect=encode) as run, \
                     mock.patch.object(fixture.subprocess, 'check_output', side_effect=probe_results):
                    with self.assertRaises(subprocess.CalledProcessError):
                        fixture.generate(root, 1)
                    self.assertEqual(fixture.generate(root, 1), video)
                    self.assertEqual(fixture.generate(root, 1), video)
                    self.assertEqual(run.call_count, 2)
                self.assertEqual(json.loads(video.with_suffix('.json').read_text())['source_frames'], 60)
