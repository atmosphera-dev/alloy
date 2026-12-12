# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import json
from pathlib import Path
import sys
import tempfile
import time
import unittest
import contextlib
import io
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from guest_test_support.media.coverage import PresentationCoverage, complement, contains
from guest_test_support.media import analyze, endpoints, receipts, suppression, visibility
import test_ark_media_test
import ark_media_test as runner
from test_media_receipts import write_receipts
from run_reference_hidden import assert_live_writes
from run_reference_wayland_probe import wait_for_recovery


class SuppressionTests(unittest.TestCase):
    def test_live_audio_requires_completed_contiguous_source_writes_across_hide_and_show(self):
        rows = [dict(sequence=i, reference_us=i * 10000, source_end_us=(i + 1) * 10000,
                     write_started_us=at, write_done_us=at + 1, silence=False, device_started=False)
                for i, at in enumerate((1, 20000, 2999999, 3000001), 1)]
        self.assertEqual(assert_live_writes(rows, 10000, 3000000)['hidden_writes'], 1)
        with self.assertRaisesRegex(AssertionError, 'Interrupted live device writes'):
            assert_live_writes([rows[0], rows[2] | {'write_done_us': 2999999}, rows[3]], 10000, 3000000)
        with self.assertRaisesRegex(AssertionError, 'Interrupted live device writes'):
            assert_live_writes([rows[0], rows[1] | {'device_started': True}, *rows[2:]], 10000, 3000000)
        with self.assertRaisesRegex(AssertionError, 'Missing source writes'):
            assert_live_writes([rows[0], rows[1] | {'silence': True}, *rows[2:]], 10000, 3000000)

    @staticmethod
    def display(last):
        rows = [dict(event='presentation-clock', compatible=True, app_us=1),
                dict(event='output-mode', output=1, refresh_millihz=60000, app_us=2)]

        def picture(at):
            return [dict(event='surface-commit', app_us=at, submitted_app_us=at, commit=at),
                    dict(event='frame-callback', app_us=at+100, commit=at),
                    dict(event='presentation-feedback', app_us=at+300, presented_app_us=at+200,
                         commit=at, submitted_app_us=at, mapping_uncertainty_us=0,
                         output=1, refresh_ns=16666667, sequence=at, flags=1)]

        return rows + [row for at in (1000, 17667, 34334, *range(400000, last+1, 16667)) for row in picture(at)]

    def test_classification_requires_the_hidden_gap_and_qualified_resumed_feedback(self):
        rows = self.display(433334)
        proof = suppression.assert_classified(rows, 35000, 399999)
        # The actual presentation ends the gap, so the recovery picture itself counts.
        self.assertEqual(proof['resumed']['commit'], 400000)
        self.assertIsNone(suppression.assert_classified(rows[:11], 35000, end=400000)['resumed'])
        with self.assertRaises(AssertionError):
            suppression.assert_classified(rows, 35000, 440000, end=450000)
        with self.assertRaises(AssertionError):
            suppression.assert_classified(rows, 35000, 425000)

    def test_probe_closes_only_after_recovery_is_confirmed(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'display.jsonl'
            pending = self.display(433334)
            recovered = self.display(3600000)
            path.write_text(''.join(json.dumps(row)+'\n' for row in pending))
            probe = mock.Mock()
            probe.poll.return_value = None

            def extend_trace(_):
                probe.stdin.close.assert_not_called()
                with path.open('a') as trace:
                    trace.writelines(json.dumps(row)+'\n' for row in recovered[len(pending):])

            with mock.patch('run_reference_wayland_probe.time.sleep', side_effect=extend_trace) as wait:
                proof = wait_for_recovery(probe, path, 35000, 399999, time.monotonic()+3)
            wait.assert_called_once()
            probe.stdin.close.assert_called_once()
            self.assertEqual(proof['resumed']['commit'], 400000)


class CoverageTests(unittest.TestCase):
    def events(self):
        return test_ark_media_test.VisibilityTests().events(900)

    def test_hidden_time_never_becomes_elapsed_coverage_and_return_resumes(self):
        coverage = PresentationCoverage()
        before = after = None
        for event in self.events():
            at = event['app_us']
            if 4000000 < at < 9000000 and event['event'] in ('frame-callback', 'presentation-feedback'):
                continue
            coverage.observe(event)
            if 3950000 < at < 4000000:
                before = coverage.seconds(1000000, 6000000)
            if at > 14000000:
                after = coverage.seconds(1000000, at)
        self.assertIsNotNone(before)
        self.assertIsNotNone(after)
        self.assertGreater(after, before)
        self.assertLess(coverage.seconds(1000000, 16000000, False), 11)
        self.assertFalse(any(contains(coverage.intervals(1000000, 16000000), at) for at in (5000000, 8000000)))

    def test_confirmed_coverage_is_monotone_despite_late_rate_classification(self):
        coverage = PresentationCoverage()
        values = []
        for event in self.events():
            if event['event'] == 'frame-callback' and 4000000 < event['app_us'] < 9000000 and event['commit'] % 2:
                continue
            coverage.observe(event)
            values.append(coverage.seconds(1000000, event['app_us']))
        self.assertEqual(values, sorted(values))

    def test_lost_feedback_tail_adds_no_credit(self):
        coverage = PresentationCoverage()
        for event in self.events():
            if event['event'] != 'presentation-feedback' or event['app_us'] < 4000000:
                coverage.observe(event)
        self.assertLessEqual(coverage.seconds(1000000, 60000000, False), 3)

    def test_delayed_feedback_splits_physical_gaps_and_cannot_extend_coverage(self):
        coverage = PresentationCoverage()
        rows = [row for row in self.events() if row['app_us'] < 2_000_000]
        delayed = [row for row in rows if row['event'] == 'presentation-feedback' and 12 <= row['commit'] <= 27]
        for row in (row for row in rows if row not in delayed):
            coverage.observe(row)
        window = (1_000_000, 3_000_000)
        self.assertFalse(contains(coverage.intervals(*window), 1_300_000))
        for row in delayed:
            coverage.observe(dict(row, app_us=2_900_000))
        self.assertTrue(contains(coverage.intervals(*window), 1_300_000))
        self.assertEqual(coverage.intervals(*window)[-1][1], max(row['presented_app_us'] for row in rows
                         if row['event'] == 'presentation-feedback'))

    def test_output_loss_and_unknown_refresh_do_not_erase_prior_valid_time(self):
        coverage=PresentationCoverage()
        for row in self.events():
            if row['app_us']>4000000:break
            coverage.observe(row)
        before=coverage.seconds(1000000,4000000,False)
        coverage.observe(dict(event='output-removed',output=2,app_us=4000000))
        self.assertEqual(coverage.seconds(1000000,8000000,False),before)
        coverage.observe(dict(event='output-mode',app_us=8000000,output=3,width=1920,height=1080,refresh_millihz=0))
        coverage.observe(dict(event='presentation-feedback',app_us=8000100,output=3,refresh_ns=0,
                              submitted_app_us=8000000,presented_app_us=8000050))
        self.assertEqual(coverage.seconds(1000000,9000000,False),before)

    def test_interval_union_and_half_open_boundaries(self):
        self.assertEqual(complement(10, 100, [(0, 15), (30, 50), (40, 60), (90, 200)]), [(15, 30), (60, 90)])
        self.assertTrue(contains([(15, 30)], 15, 29))
        self.assertFalse(contains([(15, 30)], 29, 30))

    def test_invalid_outlier_is_excluded_without_changing_pair_thresholds(self):
        video = [float(i) for i in range(0, 30, 2)]
        audio = [at + (.2 if at == 12 else .01) for at in video]
        self.assertGreater(analyze.pair(video, audio)['max_abs_offset_us'], 100000)
        result = analyze.pair(video, audio, valid_intervals=[(0, 12000000), (13000000, 30000000)])
        self.assertLess(result['max_abs_offset_us'], 11000)
        self.assertEqual(result['pairs'], analyze.pair(video, audio)['pairs'] - 1)

    def test_no_valid_av_samples_is_unavailable_not_a_pass(self):
        self.assertIsNone(analyze.pair([0., 2., 4.], [0., 2., 4.], valid_intervals=[]))
        self.assertEqual(runner.check_status(dict(recorded=True,live=None)),'INVALID')
        self.assertEqual(runner.check_status(dict(recorded=True,live=True)),'PASS')
        self.assertEqual(runner.check_status(dict(recorded=False,live=None)),'FAIL')

    def test_audio_invalid_interval_retains_missing_and_recovered_brackets(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            rows = [dict(channel='playback', status=status, app_us=at) for status, at in
                    [('ready', 100), ('timing-unavailable', 110), ('ready', 120), ('ready', 200), ('output-gone', 210)]]
            (root / 'audio-observations.jsonl').write_text(''.join(json.dumps(row)+'\n' for row in rows))
            self.assertEqual(analyze.audio_invalid_intervals(root, 300), [(100, 120), (200, 300)])

    def test_wall_cap_reports_each_minute_and_finalizes_without_valid_coverage(self):
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory);(root/'tmp').mkdir();results=root/'results';results.mkdir()
            clock=[0.]
            client=mock.Mock(events=[])
            write_receipts(root / receipts.NAME, [dict(event='finished')])
            client.finish.return_value = receipts.validate(root / receipts.NAME)
            client.wait.return_value=dict(protection='data-writes-denied',media=True,gpu_pictures=False)
            client.command.return_value = dict(id=1, capture_us=0)
            client.process.pid=123
            client.pump.side_effect=lambda _:clock.__setitem__(0,clock[0]+60)
            tracker=mock.Mock();tracker.finish.return_value=dict(passed=True,leftovers=[],observed_owned={})
            output=io.StringIO()
            with mock.patch.object(runner,'MediaClient',return_value=client), \
                 mock.patch.object(runner,'environment',return_value={}), \
                 mock.patch.object(runner,'FixtureServer') as server, \
                 mock.patch.object(runner,'ScratchTracker',return_value=tracker), \
                 mock.patch.object(runner,'verify_audio_route'), \
                 mock.patch.object(runner,'monitor_measurement',return_value=dict(chunks=1)), \
                 mock.patch.object(runner,'assessment',return_value=dict(passed=True,status='PASS',checks={})), \
                 mock.patch.object(runner.time,'monotonic',side_effect=lambda:clock[0]), \
                 mock.patch.object(runner,'wall_time',side_effect=lambda:clock[0]), \
                 mock.patch.object(runner.time,'monotonic_ns',side_effect=lambda:int(clock[0]*1e9)), \
                 mock.patch.object(runner,'cleanup_children',return_value=dict(passed=True,remaining_pids=[])), \
                 mock.patch.object(visibility,'inspect',
                    return_value=dict(valid=False,status='INVALID',invalid_intervals=[])), \
                 contextlib.redirect_stdout(output):
                server.return_value.server_port=12345
                result=runner.run_stage(root,results,'sustained',1800,
                    dict(gpu_node='/dev/dri/test',wayland_socket='/unused'),mock.Mock(),wall_deadline=3600)
            self.assertEqual(clock[0],3600)
            self.assertFalse(result['passed'])
            self.assertEqual(result['status'],'INVALID')
            self.assertEqual(result['coverage_message'],'insufficient valid coverage')
            self.assertEqual(result['collection']['valid_seconds'],0)
            self.assertEqual(output.getvalue().count('/ 30 valid minutes'),59)
            client.finish.assert_called_once()
            self.assertTrue(result['scratch_cleanup']['passed'])
            self.assertTrue(result['process_cleanup']['passed'])

    def test_valid_coverage_not_elapsed_span_owns_duration_gate(self):
        values=test_ark_media_test.ArkRunnerTests().gate_values()
        values['live']['av']['observed_span_seconds']=3600
        checks=runner.gate_checks(**values,coverage_seconds=1799.999)
        self.assertFalse(checks['duration'])
        self.assertTrue(runner.gate_checks(**values,coverage_seconds=1800)['duration'])

    def test_output_loss_message_is_plain_and_timestamped(self):
        text=str(runner.OutputUnavailable())
        self.assertRegex(text,r'^screen or sound output went away at \d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2} ')

    def test_route_query_losing_audio_server_has_same_plain_output_loss_receipt(self):
        with mock.patch.object(runner,'capture',side_effect=runner.RunFailure('audio server disconnected')):
            with self.assertRaises(runner.OutputUnavailable) as caught:
                runner.verify_audio_route(123,dict(audio_server='unix:/lost',sink=dict(index=1)))
        self.assertEqual(caught.exception.detail,'audio server disconnected')

    def test_route_loss_still_finalizes_when_native_loss_precedes_finished(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'tmp').mkdir()
            results = root / 'results'
            results.mkdir()
            client = runner.MediaClient.__new__(runner.MediaClient)
            client.process = mock.Mock(pid=123)
            client.process.wait.return_value = 0
            client.log = io.BytesIO()
            client.events, client.buffer = [], b''
            client.last_observation = float('inf')
            client.visibility_warning = None
            client.send = mock.Mock()
            client.command = mock.Mock(return_value=dict(id=1, capture_us=0))
            real_wait = client.wait

            def wait(kind, *args, **kwargs):
                if kind == 'finished':
                    return real_wait(kind, *args, **kwargs)
                if kind in ('window-configure', 'configured'):
                    geometry = dict(event=kind, width=960, height=540, scale=1)
                    client.events.append(geometry)
                    return geometry
                return dict(protection='data-writes-denied', media=True, gpu_pictures=False)

            client.wait = wait
            clock = [0]
            loss = dict(event='output-unavailable', app_us=61_000_000)
            finished = dict(event='finished', app_us=62_000_000)
            path = root / receipts.NAME
            client.receipt_reader = receipts.ReceiptReader(path)
            client.output = io.BytesIO()

            def readable(*_):
                if mock.call('quit') in client.send.call_args_list:
                    if not path.exists():
                        write_receipts(path, [loss, finished])
                    return b''
                clock[0] = 60
                return b''

            tracker = mock.Mock()
            tracker.finish.return_value = dict(passed=True, leftovers=[])
            with mock.patch.object(runner, 'MediaClient', return_value=client), \
                 mock.patch.object(runner, 'environment', return_value={}), \
                 mock.patch.object(runner, 'FixtureServer', return_value=mock.Mock(server_port=12345)), \
                 mock.patch.object(runner, 'ScratchTracker', return_value=tracker), \
                 mock.patch.object(runner, 'wait_for_picture'), \
                 mock.patch.object(runner, 'verify_audio_route', side_effect=[None,
                     runner.OutputUnavailable(60_000_000, detail='route lost')]), \
                 mock.patch.object(runner, 'monitor_measurement', return_value={}), \
                 mock.patch.object(runner, 'assessment', return_value=dict(passed=True, status='PASS')) as assess, \
                 mock.patch.object(runner, 'cleanup_children', return_value=dict(passed=True, remaining_pids=[])), \
                 mock.patch.object(visibility, 'inspect', return_value={}), \
                 mock.patch.object(runner.time, 'monotonic', side_effect=lambda: clock[0]), \
                 mock.patch.object(runner.time, 'monotonic_ns', side_effect=lambda: clock[0] * 1_000_000_000), \
                 mock.patch.object(runner, 'wall_time', side_effect=lambda: clock[0]), \
                 mock.patch.object(client, 'output', mock.Mock(read=readable)):
                client.process.poll.return_value = None
                # Advance the route-check clock on the first collection poll.
                real_poll = client.receipt_reader.poll
                def poll():
                    if not path.exists() and mock.call('quit') not in client.send.call_args_list:
                        return [dict(event='clock')]
                    return real_poll()
                with mock.patch.object(client.receipt_reader, 'poll', side_effect=poll):
                    result = runner.run_stage(root, results, 'test', 1, dict(), mock.Mock(), wall_deadline=120)
            self.assertNotIn('error', result)
            self.assertEqual(result['collection']['output_unavailable']['detail'], 'route lost')
            self.assertIn(mock.call('click 480 270', 'click-queued'), client.command.call_args_list)
            self.assertEqual(assess.call_args.args[1][-2:], [loss, finished])
            self.assertFalse(result['passed'])
            self.assertEqual(result['status'], 'INVALID')

    def test_every_probe_and_both_endpoints_survive_invalid_and_missing_observations(self):
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory)/'app';root.mkdir()
            events=[dict(event='click-queued',id=0,capture_us=1)]
            for i,at in enumerate((1000,2000,3000)):
                events.extend([dict(event='click-queued',id=i+1,capture_us=at),
                    dict(event='interaction',id=i+1,kind='pointer',capture_us=at,dispatch_us=100+i*100,
                         document=1,generation=2,outcome='accepted')])
                if i < 2:
                    events.append(dict(event='frame',sequence=i+1,response=i == 0,capture_us=110+i*100,
                                       document=1,generation=2,ready_app_us=at+20))
                    identity=dict(commit=i+1,picture_sequence=i+1,document=1,generation=2,
                                  ready_app_us=at+20,submitted_app_us=at+30)
                    events.extend([dict(event='surface-commit', **identity, app_us=at+31, source_update=True),
                                   dict(event='presentation-feedback', **identity, app_us=at+61, presented_app_us=at+60)])
            result=endpoints.export(events,root,[(1500,2500)])
            self.assertEqual(result['probes'],3)
            self.assertEqual(result['missing_commit'],1)
            self.assertEqual(result['missing_presentation'],1)
            self.assertEqual(result['raw_commit']['samples'],2)
            self.assertEqual(result['valid_commit']['samples'],1)
            self.assertEqual(result['valid_commit']['p95_us'],30)
            self.assertEqual(result['valid_presentation']['p95_us'],60)
            rows=[json.loads(line) for line in (root.parent/'input-probes.jsonl').read_text().splitlines()]
            self.assertEqual(len(rows),3)
            self.assertFalse(rows[0]['presentation_valid'])
            self.assertTrue(rows[1]['presentation_valid'])
            self.assertTrue(rows[2]['missing_presentation'])

    def test_missing_probe_counts_failures_only_in_continuous_visible_windows(self):
        events = [dict(event='click-queued', id=index, capture_us=at)
                  for index, at in enumerate((1, 100, 200, 300, 400))]
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / 'app'
            root.mkdir()
            result = endpoints.export(events, root, [(100, 150), (175, 350)])
            self.assertEqual(result['missing_presentation'], 4)
            self.assertEqual(result['valid_order_failed'], 1)  # Only [200, 300) is wholly observable.
            intervals = [(100, 150), (175, 350), (400, 500), (600, 700)]
            for observation_end, failures in ((500, 2), (650, 1)):
                with self.subTest(observation_end=observation_end):
                    result = endpoints.export(events, root, intervals, observation_end_app_us=observation_end)
                    self.assertEqual(result['missing_presentation'], 4)
                    self.assertEqual(result['valid_order_failed'], failures)

    def test_trace_rejects_stale_frames_rejected_dispatch_and_wrong_feedback(self):
        click = dict(event='click-queued', id=42, capture_us=100)
        identity = dict(document=1, generation=4)
        receipt = dict(event='interaction', id=42, kind='pointer', capture_us=100, dispatch_us=10,
                       outcome='accepted', **identity)
        frame = dict(event='frame', sequence=7, response=True, capture_us=11, ready_app_us=0, **identity)
        commit = dict(event='surface-commit', commit=8, picture_sequence=7, submitted_app_us=300,
                      app_us=301, source_update=True, ready_app_us=200, **identity)
        feedback = dict(event='presentation-feedback', commit=8, picture_sequence=7, submitted_app_us=300,
                        presented_app_us=400, app_us=401)
        events = [click, receipt, frame, commit, feedback]
        self.assertEqual(endpoints.trace(events, click, True, 402)[3], feedback)
        self.assertIsNone(endpoints.trace(events, click, True, 401)[3])
        for index, change in [(1, dict(outcome='rejected')), (1, dict(id=43)),
                              (2, dict(capture_us=9)), (2, dict(response=False)),
                              (3, dict(picture_sequence=6)), (4, dict(commit=9)),
                              (4, dict(picture_sequence=6)), (4, dict(presented_app_us=299))]:
            with self.subTest(change=change):
                altered = events.copy()
                altered[index] = dict(altered[index], **change)
                self.assertIsNone(endpoints.trace(altered, click, True)[3])
        self.assertIsNone(endpoints.trace([click, receipt, frame, feedback, commit], click, True)[3])


if __name__ == '__main__':
    unittest.main()
