# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import json
from pathlib import Path
import sys
import tempfile
import unittest
import contextlib
import io
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from guest_test_support.media.coverage import PresentationCoverage, complement, contains
from guest_test_support.media import analyze, visibility, endpoints
import test_ark_media_test
import ark_media_test as runner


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

    def test_output_loss_and_unknown_refresh_do_not_erase_prior_valid_time(self):
        coverage=PresentationCoverage()
        for row in self.events():
            if row['app_us']>4000000:break
            coverage.observe(row)
        before=coverage.seconds(1000000,4000000,False)
        coverage.observe(dict(event='output-removed',output=2,app_us=4000000))
        self.assertEqual(coverage.seconds(1000000,8000000,False),before)
        coverage.observe(dict(event='output-mode',app_us=8000000,output=3,width=1920,height=1080,refresh_millihz=0))
        coverage.observe(dict(event='presentation-feedback',app_us=8000100,output=3,refresh_ns=0,submitted_app_us=8000000))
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
            client.wait.return_value=dict(protection='data-writes-denied',media=True,gpu_pictures=False)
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

    def test_every_probe_and_both_endpoints_survive_invalid_and_missing_observations(self):
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory)/'app';root.mkdir()
            events=[dict(event='click-queued',id=0,capture_us=1)]
            for i,at in enumerate((1000,2000,3000)):
                events.extend([dict(event='click-queued',id=i+1,capture_us=at),
                    dict(event='interaction',id=i+1,kind='pointer',capture_us=at,dispatch_us=100+i*100,outcome='accepted')])
            for i,response in enumerate((True,False)):
                events.append(dict(event='frame',sequence=i+1,response=response,capture_us=110+i*100))
            commits=[dict(event='surface-commit',commit=i+1,picture_sequence=i+1,submitted_app_us=1030+i*1000) for i in range(2)]
            presented=[dict(commit=i+1,picture_sequence=i+1,app_us=1060+i*1000,response=response)
                       for i,response in enumerate((True,False))]
            for name,rows in (('display',commits),('presented',presented)):
                (root/(name+'.jsonl')).write_text(''.join(json.dumps(row)+'\n' for row in rows))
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


if __name__ == '__main__':
    unittest.main()
