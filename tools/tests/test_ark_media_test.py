# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import contextlib
import copy
import io
import json
import math
import os
import signal
import socket
import stat
import subprocess
from pathlib import Path
from array import array
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import ark_media_test as runner
from package_ark_media_test import ark_fixture
from guest_test_support.media import client as private_client
from guest_test_support.media import analyze, numbered_av, receipts, visibility
from guest_test_support import desktop_isolation
from test_media_receipts import write_receipts


class ArkRunnerTests(unittest.TestCase):
    def test_close_forces_and_reaps_an_unresponsive_consumer(self):
        client = runner.MediaClient.__new__(runner.MediaClient)
        calls = mock.Mock()
        client.process, client.log, client.send = calls.process, calls.log, calls.send
        client.process.poll.return_value = None
        client.process.wait.side_effect = [subprocess.TimeoutExpired('consumer', 15), 0]

        client.close()

        self.assertEqual([call[0] for call in calls.mock_calls], [
            'process.poll', 'send', 'process.wait', 'process.kill', 'process.wait', 'log.close'])

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.state = self.root.parent / (self.root.name + '-state')
        self.addCleanup(runner.shutil.rmtree, self.state, True)
        env = mock.patch.dict(os.environ, {'XDG_STATE_HOME': str(self.state)})
        env.start()
        self.addCleanup(env.stop)
        self.results = self.state / 'alloy-guest-test/results'

    def test_render_node_selection_prefers_boot_gpu_and_records_identity(self):
        sysfs = self.root / 'drm'
        devfs = self.root / 'dev'
        devfs.mkdir()
        for minor, boot, driver in ((128, 0, 'amdgpu'), (129, 1, 'i915')):
            (devfs / f'renderD{minor}').touch()
            device = sysfs / f'renderD{minor}' / 'device'
            device.mkdir(parents=True)
            (device / 'uevent').write_text(f'DRIVER={driver}\nPCI_ID=8086:1234\n')
            (device / 'boot_vga').write_text(str(boot))
            (device / 'label').write_text(f'Test GPU {minor}\n')
        with mock.patch.object(runner, 'usable_render_node', return_value=True):
            self.assertEqual(runner.select_render_node(sysfs=sysfs, devfs=devfs),
                             dict(node='/dev/dri/renderD129', driver='i915', name='Test GPU 129',
                                  pci_id='8086:1234', pci_slot=None))
            self.assertEqual(runner.select_render_node('/dev/dri/renderD128', sysfs=sysfs)['driver'], 'amdgpu')
            with self.assertRaisesRegex(runner.RunFailure, 'Use --render-node'):
                runner.select_render_node('/dev/dri/card0', sysfs=sysfs)
        with mock.patch.object(runner, 'usable_render_node', return_value=False):
            for override in (None, '/dev/dri/renderD128'):
                with self.assertRaisesRegex(runner.RunFailure, 'No usable DRM render node'):
                    runner.select_render_node(override, sysfs=sysfs, devfs=devfs)

    def test_render_node_requires_the_native_grants_exact_character_device(self):
        node = Path('/dev/dri/renderD128')
        for mode, major, minor, expected in ((stat.S_IFCHR, 226, 128, True),
              (stat.S_IFLNK, 226, 128, False), (stat.S_IFCHR, 226, 129, False),
              (stat.S_IFREG, 226, 128, False), (stat.S_IFCHR, 1, 128, False)):
            info = mock.Mock(st_mode=mode, st_rdev=os.makedev(major, minor))
            with mock.patch.object(Path, 'lstat', return_value=info), \
                 mock.patch.object(runner.os, 'access', return_value=True):
                self.assertEqual(runner.usable_render_node(node), expected)

    def test_selected_render_node_requires_a_matching_picture_after_navigation(self):
        gpu = {'gpu': {'node': '/dev/dri/renderD128'}}
        self.assertEqual(runner.picture_arguments(gpu), ['--gpu-adapter', '/dev/dri/renderD128'])
        self.assertEqual(runner.picture_arguments({}), [])

        # Exercise the real event wait. An old DMA-BUF or a new CPU frame
        # cannot satisfy the GPU gate, even if prepared advertised support.
        client = runner.MediaClient.__new__(runner.MediaClient)
        old_gpu = dict(event='frame', gpu=True, numbered=True)
        cpu = dict(event='frame', gpu=False, numbered=True)
        client.events = [old_gpu, cpu]
        client.pump = mock.Mock()
        numbered = lambda event: event['numbered']
        with mock.patch.object(runner.time, 'monotonic', side_effect=[0, 61]):
            with self.assertRaisesRegex(runner.RunFailure, 'Timed out waiting for frame'):
                runner.wait_for_picture(client, gpu, numbered, after=1)
        self.assertIs(runner.wait_for_picture(client, {}, numbered, after=1), cpu)
        fresh_gpu = old_gpu.copy()
        client.events += [dict(old_gpu, numbered=False), fresh_gpu]
        self.assertIs(runner.wait_for_picture(client, gpu, numbered, after=1), fresh_gpu)

    def test_state_paths_use_xdg_default_and_refuse_writes_to_bundle_or_builds(self):
        home = self.root.parent / (self.root.name + '-home')
        with mock.patch.object(Path, 'home', return_value=home):
            for value in ('', 'relative'):
                with mock.patch.dict(os.environ, {'XDG_STATE_HOME': value}):
                    self.assertEqual(runner.state_directory(self.root), home / '.local/state/alloy-guest-test')
            for value in (self.root / 'state', home / 'Builds/state'):
                with mock.patch.dict(os.environ, {'XDG_STATE_HOME': str(value)}):
                    with self.assertRaisesRegex(runner.RunFailure, 'outside the bundle and ~/Builds'):
                        runner.state_directory(self.root)

    def test_fixture_disconnects_are_quiet_but_other_errors_are_saved(self):
        server = runner.FixtureServer.__new__(runner.FixtureServer)
        server.error_path = self.root / 'fixture-errors.log'
        server.error_lock = runner.threading.Lock()
        terminal = io.StringIO()
        with contextlib.redirect_stderr(terminal):
            for error in (ConnectionResetError('browser closed'), BrokenPipeError('browser closed')):
                try:
                    raise error
                except type(error):
                    server.handle_error(None, ('127.0.0.1', 1234))
            self.assertFalse(server.error_path.exists())
            try:
                raise ValueError('unexpected request failure')
            except ValueError:
                server.handle_error(None, ('127.0.0.1', 1234))
        self.assertEqual(terminal.getvalue(), '')
        self.assertIn('ValueError: unexpected request failure', server.error_path.read_text())

    def sink(self, index=1, card=1):
        name = f'alsa_output.pci-{index}.hdmi-stereo'
        return dict(index=index, card=card, name=name, monitor_source_name=name + '.monitor',
                    sample_specification='s32le 2ch 48000Hz', latency={'actual': 1200, 'configured': 20000},
                    properties={'alsa.card': str(card), 'device.api': 'alsa', 'device.class': 'sound'})

    def card(self, index=1):
        return dict(index=index, name=f'alsa_card.pci-{index}', active_profile='output:hdmi-stereo',
                     properties={'device.api': 'alsa', 'api.alsa.card': str(index)})

    def test_selects_current_default_hdmi_and_records_hardware_metadata(self):
        sink = self.sink()
        null = dict(name='alloy_app', monitor_source_name='alloy_app.monitor', properties={})
        selected, metadata = runner.select_sink([null, sink], sink['name'], [self.card()])
        self.assertEqual(selected, sink)
        self.assertEqual(metadata['name'], sink['name'])
        self.assertEqual(metadata['card'], dict(index=1, name='alsa_card.pci-1', alsa_card='1'))
        self.assertEqual(metadata['profile'], 'output:hdmi-stereo')
        self.assertEqual(metadata['sample_specification'], 's32le 2ch 48000Hz')
        self.assertEqual(metadata['reported_latency'], sink['latency'])

    def test_virtual_or_network_default_never_falls_back_to_other_hardware(self):
        real = self.sink()
        for name in ('alloy_app', 'auto_null', 'tunnel.remote', 'alsa_output.fake'):
            virtual = dict(name=name, monitor_source_name=name + '.monitor', card=None, properties={})
            with self.subTest(name=name), self.assertRaisesRegex(runner.RunFailure, 'real ALSA hardware'):
                runner.select_sink([real, virtual], name, [self.card()])

    def test_missing_default_never_selects_a_different_sink(self):
        with self.assertRaises(runner.RunFailure):
            runner.select_sink([self.sink()], 'missing', [self.card()])

    def test_multiple_hardware_outputs_use_only_the_current_default(self):
        first, second = self.sink(1, 1), self.sink(2, 2)
        second['name'] = second['name'].replace('hdmi-stereo', 'analog-stereo')
        second['monitor_source_name'] = second['name'] + '.monitor'
        selected, _ = runner.select_sink([first, second], second['name'], [self.card(1), self.card(2)])
        self.assertEqual(selected, second)

    def test_alsa_named_filter_or_missing_alsa_card_is_not_hardware(self):
        for properties in ({'device.api': 'pipewire', 'alsa.card': '1'},
                           {'device.api': 'alsa', 'device.class': 'filter', 'alsa.card': '1'}):
            sink = self.sink()
            sink['properties'] = properties
            with self.assertRaises(runner.RunFailure):
                runner.select_sink([sink], sink['name'], [self.card()])
        sink = self.sink()
        with self.assertRaises(runner.RunFailure):
            runner.select_sink([sink], sink['name'], [])

    def test_pipewire_alsa_properties_and_dictionary_profile_are_recorded(self):
        sink, card = self.sink(), self.card()
        sink['properties'].pop('alsa.card')
        card['active_profile'] = {'name': 'output:hdmi-stereo'}
        _, metadata = runner.select_sink([sink], sink['name'], [card])
        self.assertEqual(metadata['card']['alsa_card'], '1')
        self.assertEqual(metadata['profile'], 'output:hdmi-stereo')

    def test_pipewire_pactl_schema_links_hardware_card_and_monitor(self):
        sink = self.sink()
        del sink['card']
        sink['properties']['device.id'] = '1'
        sink['monitor_source'] = sink.pop('monitor_source_name')
        selected, metadata = runner.select_sink([sink], sink['name'], [self.card()])
        self.assertEqual(selected, sink)
        self.assertEqual(metadata['card']['index'], 1)
        sink['properties']['device.id'] = '2'
        with self.assertRaises(runner.RunFailure):
            runner.select_sink([sink], sink['name'], [self.card()])

    def test_monitor_must_match_selected_sink(self):
        sink = self.sink()
        sink['monitor_source_name'] = 'alloy_app.monitor'
        with self.assertRaises(runner.RunFailure):
            runner.select_sink([sink], sink['name'], [self.card()])

    def test_stream_route_is_checked_without_mutation(self):
        hardware = dict(audio_server='unix:/socket', sink=self.sink())
        stream = dict(sink=1, properties={'application.process.id': '123'})
        with mock.patch.object(runner, 'capture', return_value=json.dumps([stream]).encode()) as query:
            runner.verify_audio_route(123, hardware)
            self.assertEqual(query.call_args.args[0], ['pactl', '--format=json', 'list', 'sink-inputs'])
        stream['sink'] = 2
        with mock.patch.object(runner, 'capture', return_value=json.dumps([stream]).encode()):
            with self.assertRaises(runner.RunFailure):
                runner.verify_audio_route(123, hardware)

    def test_monitor_result_preserves_route_and_signed_device_latency(self):
        from guest_test_support.media import analyze
        route = dict(mode='sink-input-on-selected-sink', sink_name=self.sink()['name'],
                     sink_index=1, sink_input=42, monitor_source_index=7)
        (self.root / 'monitor-route.json').write_text(json.dumps(route))
        rows = [dict(route, latency_us=latency, sink_us=20000, frames=480) for latency in (-12000, 3000)]
        (self.root / 'monitor.jsonl').write_text(''.join(json.dumps(row) + '\n' for row in rows))
        result = runner.monitor_measurement(self.root, dict(sink=self.sink()), analyze)
        self.assertEqual(result['reported_latency_us'], dict(min=-12000, max=3000))
        self.assertEqual(result['frames'], 960)
        self.assertEqual(result['route']['sink_input'], 42)
        rows[-1]['sink_input'] = 43
        (self.root / 'monitor.jsonl').write_text(''.join(json.dumps(row) + '\n' for row in rows))
        with self.assertRaisesRegex(runner.RunFailure, 'route changed'):
            runner.monitor_measurement(self.root, dict(sink=self.sink()), analyze)

    def test_protected_startup_refusal_is_immediate_not_a_weaker_retry(self):
        client = runner.MediaClient.__new__(runner.MediaClient)
        client.process = mock.Mock()
        client.log = io.BytesIO()
        client.scratch = mock.Mock()
        client.events, client.buffer = [], b''
        client.last_observation = float('inf')
        client.visibility_warning = visibility.LiveWarning()
        event = b'GUEST_MEDIA_EVENT {"event":"closed","reason":"protection-unavailable"}\n'
        with mock.patch.object(client, 'read_output', return_value=event):
            with self.assertRaisesRegex(runner.RunFailure, 'Protected guest refused startup'):
                client.pump()

    def test_live_receipts_ignore_diagnostics_and_recheck_after_exit(self):
        path = self.root / receipts.NAME
        diagnostic = (b'GUEST_MEDIA_EVENT {broken}\n'
                      b'GUEST_MEDIA_EVENT {"event":"output-unavailable","app_us":1}\n'
                      b'GUEST_MEDIA_EVENT {"event":"finished"}\n' + runner.DIAGNOSTIC_PREFIX + b'not json\n')
        pcm = dict(event='pcm', frames=480)
        finished = dict(event='finished', ok=True)
        with mock.patch.object(runner.subprocess, 'Popen') as launch:
            launch.return_value.poll.return_value = None
            client = runner.MediaClient(self.root, self.root, {}, [], mock.Mock(), receipt_capacity=2)
        self.addCleanup(client.close)
        launch.return_value.poll.return_value = 0
        with (self.root / 'consumer-stream.log').open('ab') as sink:
            sink.write(diagnostic)
        launch.return_value.poll.return_value = None
        client.pump(0)
        self.assertEqual(client.events, [])
        self.assertEqual((self.root / 'consumer.log').read_bytes(), diagnostic)
        write_receipts(path, [pcm, finished])
        client.pump(0)  # Stdout remains quiet while the mapping advances.
        self.assertEqual(client.events, [pcm, finished])

        def exit_and_damage(timeout):
            with path.open('r+b') as output:
                output.seek(80)
                output.write(b'[')
            return 0

        launch.return_value.poll.return_value = None
        launch.return_value.wait.side_effect = exit_and_damage
        with self.assertRaisesRegex(receipts.ReceiptError, 'checksum'):
            client.finish()
        launch.return_value.poll.return_value = 0

    def test_monitor_receipts_must_cover_captured_pcm(self):
        route = dict(event='monitor-route', mode='sink-input-on-selected-sink', sink_name=self.sink()['name'],
                     sink_input=5, sink_index=self.sink()['index'], monitor_source_index=9)
        row = dict(route, event='monitor-sample', first_sample=0, frames=2, timing_valid=False)
        (self.root / 'monitor.f32').write_bytes(bytes(24))
        for timing in ([], [row], [dict(row, first_sample=1, frames=3)]):
            with self.subTest(timing=timing):
                path = self.root / receipts.NAME
                write_receipts(path, [route, *timing, dict(event='finished')])
                with self.assertRaisesRegex(receipts.ReceiptError, 'Monitor timing grading receipts'):
                    runner.monitor_measurement(self.root, dict(sink=self.sink()), analyze,
                                               evidence=receipts.validate(path))

    def test_sealed_monitor_measurement_checks_route_on_every_row(self):
        route = dict(event='monitor-route', mode='sink-input-on-selected-sink', sink_name=self.sink()['name'],
                     sink_input=5, sink_index=self.sink()['index'], monitor_source_index=9)
        row = dict(route, event='monitor-sample', first_sample=0, frames=3,
                   first_app_us=1_000_000, latency_us=-12000, sink_us=20_000)
        missing = dict(row, first_sample=3, frames=0, timing_valid=False, missing_frames=12)
        (self.root / 'monitor.f32').write_bytes(bytes(24))
        path = self.root / receipts.NAME
        write_receipts(path, [route, row, missing, dict(event='finished')])
        result = runner.monitor_measurement(self.root, dict(sink=self.sink()), analyze,
                                            evidence=receipts.validate(path))
        self.assertEqual(result['reported_latency_us'], dict(min=-12000, max=-12000))
        self.assertEqual(result['missing_monitor_frames'], 12)
        self.assertEqual(result['frames'], 3)
        for changed in (dict(row, sink_input=6), row):
            write_receipts(path, [route, changed, dict(missing, sink_input=6), dict(event='finished')])
            with self.assertRaisesRegex(runner.RunFailure, 'route changed'):
                runner.monitor_measurement(self.root, dict(sink=self.sink()), analyze,
                                           evidence=receipts.validate(path))

    def test_private_disk_paths_preserve_existing_wayland_and_audio_sockets(self):
        hardware = dict(audio_server='unix:/run/user/1000/pulse/native', sink=self.sink(),
                        wayland_display='desktop', xdg_runtime_dir='/run/user/1000')
        with mock.patch.dict(os.environ, {'WAYLAND_DISPLAY': 'desktop', 'XDG_RUNTIME_DIR': '/run/user/1000',
                                         'DISPLAY': ':0', runner.DIAGNOSTIC_ENV: '1'}):
            env = runner.environment(self.root, self.root / 'runtime', hardware)
        for key in ('HOME', 'TMPDIR', 'XDG_CONFIG_HOME', 'XDG_CACHE_HOME', 'XDG_DATA_HOME', 'XDG_STATE_HOME'):
            self.assertTrue(Path(env[key]).is_relative_to(self.root))
        self.assertEqual(env['PULSE_SERVER'], hardware['audio_server'])
        self.assertEqual(env['PULSE_SINK'], hardware['sink']['name'])
        self.assertEqual(env['LANG'], 'C.UTF-8')
        self.assertEqual(env['WAYLAND_DISPLAY'], 'desktop')
        self.assertEqual(env['XDG_RUNTIME_DIR'], '/run/user/1000')
        self.assertNotIn('DISPLAY', env)
        self.assertNotIn(runner.DIAGNOSTIC_ENV, env)

    def test_media_client_separates_diagnostic_frames_even_across_file_reads(self):
        record = dict(event='status', render_process_id=77, player_id=12, time_ticks_us=9876,
                      group='PipelineStatus', code=17)
        encoded = runner.DIAGNOSTIC_PREFIX + json.dumps(record).encode() + b'\n'
        env = {}
        with mock.patch.object(runner.subprocess, 'Popen') as launch:
            launch.return_value.poll.return_value = 0
            client = runner.MediaClient(self.root, self.root, env, [], mock.Mock(), interactive=True,
                                        media_diagnostics=True)
            self.addCleanup(lambda: None if client.log.closed else client.close())
            self.assertEqual(launch.call_args.kwargs['env'][runner.DIAGNOSTIC_ENV], '1')
        self.assertNotIn(runner.DIAGNOSTIC_ENV, env)
        ordinary = b'GUEST_MEDIA_EVENT {"event":"finished"}\n'
        path = self.root / 'consumer-stream.log'
        with path.open('ab') as child:
            child.write(encoded[:10]); child.flush()
            self.assertEqual(client.ingest_output(client.read_output(0)), [])
            child.write(encoded[10:] + ordinary); child.flush()
        self.assertEqual(client.ingest_output(client.read_output(0)), [dict(event='finished')])
        client.close()
        self.assertEqual((self.root / 'consumer.log').read_bytes(), ordinary)
        self.assertEqual(json.loads((self.root / runner.DIAGNOSTIC_RESULTS).read_text()), record)
        self.assertEqual(client.diagnostic_records, 1)

    def test_media_client_default_does_not_create_diagnostic_file(self):
        with mock.patch.object(runner.subprocess, 'Popen') as launch:
            launch.return_value.poll.return_value = 0
            client = runner.MediaClient(self.root, self.root, {}, [], mock.Mock())
            try:
                self.assertNotIn(runner.DIAGNOSTIC_ENV, launch.call_args.kwargs['env'])
                with self.assertRaisesRegex(runner.RunFailure, 'without opt-in'):
                    client.ingest_output(runner.DIAGNOSTIC_PREFIX + b'{}\n')
            finally:
                client.close()
        self.assertFalse((self.root / runner.DIAGNOSTIC_RESULTS).exists())

    def test_existing_private_fixture_never_inherits_desktop_sink(self):
        env = dict(PULSE_SINK='alsa_output.desktop.analog-stereo')
        with mock.patch.object(private_client, 'environment', return_value=env), \
             mock.patch.object(private_client, 'AudioService') as service, \
             mock.patch.object(private_client.subprocess, 'Popen') as spawn:
            service.return_value.server = 'unix:/private/pulse.socket'
            client = private_client.Client(self.root / 'out', self.root, playback=True)
            self.addCleanup(client.log.close)
            self.assertEqual(spawn.call_args.kwargs['env']['PULSE_SINK'], 'alloy_app')
            self.assertEqual(spawn.call_args.kwargs['env']['PULSE_SERVER'], 'unix:/private/pulse.socket')

    def test_desktop_isolation_inputs_keep_the_real_compositor_and_pass_poison_fds(self):
        with contextlib.ExitStack() as stack:
            compositor = stack.enter_context(socket.socket(socket.AF_UNIX))
            compositor.bind(str(self.root / 'desktop'))
            compositor.listen()
            hardware = dict(gpu=dict(node='/dev/dri/renderD128'), xdg_runtime_dir=str(self.root),
                            wayland_display='desktop')
            isolation, env, fds = runner.desktop_isolation_inputs(stack, hardware, {'PULSE_SERVER': 'pulse'}, self.root)
            connection, _ = compositor.accept()
            stack.enter_context(connection)
            self.assertEqual(env['PULSE_SERVER'], 'pulse')
            self.assertNotEqual(env['WAYLAND_DISPLAY'], str(self.root / 'desktop'))
            self.assertEqual(len(isolation.handles), 4)
            self.assertIn(int(env['WAYLAND_SOCKET']), fds)
            isolation.check_listeners()
            with mock.patch.object(runner.subprocess, 'Popen') as spawn:
                client = runner.MediaClient(self.root, self.root, env, ['--wayland-window'], mock.Mock(), pass_fds=fds)
                stack.callback(client.log.close)
                stack.callback(client.output.close)
                self.assertIs(spawn.call_args.kwargs['env'], env)
                self.assertEqual(spawn.call_args.kwargs['pass_fds'], fds)
            poison = stack.enter_context(socket.socket(socket.AF_UNIX))
            poison.connect(env['WAYLAND_DISPLAY'])
            with self.assertRaisesRegex(AssertionError, 'DESKTOP_SOCKET_CONNECTED: wayland'):
                isolation.check_listeners()
        with self.assertRaisesRegex(runner.RunFailure, 'requires a selected render node'):
            runner.desktop_isolation_inputs(None, {}, {}, self.root)

    def test_preexisting_scratch_is_untouched(self):
        existing = self.root / 'alloy-guest-existing'
        existing.mkdir()
        tracker = runner.ScratchTracker(os.getpid(), self.root)
        self.assertTrue(tracker.finish()['passed'])
        self.assertTrue(existing.is_dir())

    def test_owned_scratch_leftover_fails_without_deleting(self):
        tracker = runner.ScratchTracker(os.getpid(), self.root)
        path = self.root / 'alloy-guest-ours'
        path.mkdir()
        info = path.stat()
        tracker.owned[str(path)] = dict(device=info.st_dev, inode=info.st_ino, uid=info.st_uid)
        check = tracker.finish()
        self.assertFalse(check['passed'])
        self.assertEqual(check['leftovers'][0]['attribution'], 'observed in an owned runtime process')
        self.assertTrue(path.is_dir())

    def test_fast_failure_unattributed_scratch_is_reported_not_deleted(self):
        tracker = runner.ScratchTracker(os.getpid(), self.root)
        path = self.root / 'alloy-guest-unattributed'
        path.mkdir()
        check = tracker.finish()
        self.assertFalse(check['passed'])
        self.assertIn('ownership unproven', check['leftovers'][0]['attribution'])
        self.assertTrue(path.is_dir())

    def test_product_removed_scratch_passes(self):
        tracker = runner.ScratchTracker(os.getpid(), self.root)
        path = self.root / 'alloy-guest-ours'
        path.mkdir()
        info = path.stat()
        tracker.owned[str(path)] = dict(device=info.st_dev, inode=info.st_ino, uid=info.st_uid)
        path.rmdir()
        self.assertTrue(tracker.finish()['passed'])

    def test_scratch_attribution_observes_owned_process_descriptor(self):
        tracker = runner.ScratchTracker(os.getpid(), self.root)
        path = self.root / 'alloy-guest-held'
        path.mkdir()
        child = subprocess.Popen([sys.executable, '-c',
            'import os,signal,sys;fd=os.open(sys.argv[1],os.O_RDONLY|os.O_DIRECTORY);print("ready",flush=True);signal.pause()',
            str(path)], stdout=subprocess.PIPE, text=True)
        try:
            self.assertEqual(child.stdout.readline().strip(), 'ready')
            tracker.observe()
            self.assertEqual(tracker.owned[str(path)]['observed_pid'], child.pid)
            self.assertFalse(tracker.finish()['passed'])
        finally:
            child.terminate()
            child.wait(timeout=10)
            child.stdout.close()

    def test_owned_subreaper_cleanup_reaps_detached_grandchild(self):
        helper = '''
import ctypes,os,subprocess,sys,time
import ark_media_test as runner
assert ctypes.CDLL(None).prctl(36,1,0,0,0)==0
code="import subprocess,sys;child=subprocess.Popen([sys.executable,'-c','import signal;signal.pause()'],start_new_session=True);print(child.pid,flush=True)"
parent=subprocess.Popen([sys.executable,'-c',code],stdout=subprocess.PIPE,text=True)
grandchild=int(parent.stdout.readline())
parent.wait(timeout=10)
runner.cleanup_children()
assert not os.path.exists('/proc/'+str(grandchild)),grandchild
print('OWNED_DESCENDANTS_REAPED')
'''
        env = dict(os.environ, PYTHONPATH=str(Path(runner.__file__).parent))
        output = subprocess.check_output([sys.executable, '-c', helper], env=env, text=True, timeout=30)
        self.assertIn('OWNED_DESCENDANTS_REAPED', output)

    def test_each_stage_exit_checks_scratch_and_cleans_only_owned_children(self):
        (self.root / 'tmp').mkdir()
        for mode in ('normal', 'failure', 'interrupt', 'cleanup-failure', 'isolation', 'isolation-leak',
                     'isolation-no-gpu', 'isolation-gpu-exited'):
            results = self.root / mode
            results.mkdir()
            clock = [0]
            tracker = mock.Mock()
            tracker.finish.return_value = dict(passed=True, leftovers=[], observed_owned={})
            fake_client = mock.Mock()
            fake_client.wait.return_value = dict(protection='data-writes-denied', media=True, gpu_pictures=False)
            fake_client.process.pid = 123
            fake_client.events = []
            path = results / receipts.NAME
            write_receipts(path, [dict(event='finished')])
            fake_client.finish.return_value = receipts.validate(path)
            fake_client.pump.side_effect = lambda _: clock.__setitem__(0, clock[0] + 20)
            isolated = mode.startswith('isolation')
            hardware = dict(wayland_socket='/run/user/1000/desktop')
            poisoned_env, fds = {'WAYLAND_DISPLAY': 'poison'}, (42, 43)
            isolation = mock.Mock()
            owned = mock.Mock()
            roles = ('wait-owner', 'supervisor', 'browser', 'zygote')
            if mode != 'isolation-no-gpu':
                roles += ('gpu-process',)
            owned.members = [dict(pid=pid, role=role) for pid, role in enumerate(roles, 1)]
            owned.live_roles.return_value = set(roles) - ({'gpu-process'} if mode == 'isolation-gpu-exited' else set())
            real_isolation = desktop_isolation.DesktopIsolation()
            real_isolation.values = {}
            real_isolation.handles = set()
            real_isolation.listeners = {}
            isolation.check_guest.side_effect = real_isolation.check_guest
            picture = dict(event='frame', gpu=isolated, numbered=True)
            if isolated:
                node = '/dev/dri/renderD128'
                hardware['gpu'] = dict(node=node)
                prepared = dict(protection='data-writes-denied', media=True, gpu_pictures=True,
                                limits=json.dumps(dict(requested_render_node=node,
                                                       render_device_exception=node + ' WRITE_FILE;')))
                fake_client.wait.return_value = prepared
                if mode == 'isolation-leak':
                    isolation.check_guest.side_effect = AssertionError('guest inherited desktop descriptor')

            def env(path, *_):
                if mode == 'failure':
                    raise runner.RunFailure('expected startup failure')
                if mode == 'interrupt':
                    raise KeyboardInterrupt()
                return dict(WAYLAND_DISPLAY='desktop', XDG_RUNTIME_DIR='/run/user/1000')

            with mock.patch.object(runner, 'ScratchTracker', return_value=tracker), \
                 real_isolation, \
                 mock.patch.object(desktop_isolation, 'OwnedProcesses', return_value=owned), \
                 mock.patch.object(desktop_isolation, 'entries', return_value={}), \
                 mock.patch.object(desktop_isolation, 'handles', return_value=set()), \
                 mock.patch.object(runner, 'environment', side_effect=env), \
                 mock.patch.object(runner, 'MediaClient', return_value=fake_client) as launch, \
                 mock.patch.object(runner, 'desktop_isolation_inputs', return_value=(isolation, poisoned_env, fds)), \
                 mock.patch.object(runner, 'wait_for_picture', return_value=picture) as delivery, \
                 mock.patch.object(runner, 'verify_audio_route'), \
                 mock.patch.object(runner, 'monitor_measurement', return_value=dict(chunks=1)), \
                 mock.patch.object(runner, 'assessment', return_value=dict(passed=True, checks={})), \
                 mock.patch.object(visibility, 'inspect', return_value=dict(valid=True, status='VALID')), \
                 mock.patch.object(runner, 'cleanup_children', return_value=dict(passed=True, remaining_pids=[])) as cleanup, \
                 mock.patch.object(runner.subprocess, 'Popen', side_effect=AssertionError('Runner started an extra process')), \
                 mock.patch.object(runner, 'FixtureServer') as server, \
                 mock.patch.object(runner.time, 'monotonic', side_effect=lambda: clock[0]), \
                 contextlib.redirect_stdout(io.StringIO()):
                server.return_value.server_port = 12345
                if mode == 'cleanup-failure':
                    cleanup.side_effect = OSError('expected cleanup failure')
                if mode == 'interrupt':
                    with self.assertRaises(KeyboardInterrupt):
                        runner.run_stage(self.root, results, 'test', 0, hardware, mock.Mock())
                else:
                    result = runner.run_stage(self.root, results, 'test', 0, hardware, mock.Mock(),
                                              desktop_isolation_dir=self.root if isolated else None)
                    self.assertEqual(result['passed'], mode in ('normal', 'isolation'))
                if mode in ('normal', 'cleanup-failure'):
                    self.assertEqual(launch.call_args.args[3], ['--wayland-window'])
                    self.assertEqual(launch.call_args.kwargs['pass_fds'], ())
                if isolated:
                    self.assertEqual(launch.call_args.args[2:4], (poisoned_env, ['--wayland-window', '--gpu-adapter', node]))
                    self.assertEqual(launch.call_args.kwargs['pass_fds'], fds)
                    isolation.check_app.assert_called_once_with(123)
                    self.assertEqual(delivery.call_args.args[:2], (fake_client, hardware))
                    self.assertEqual(isolation.check_guest.call_args.args, (123, self.root / 'runtime'))
                    self.assertEqual(isolation.check_guest.call_args.kwargs, dict(require_gpu=True))
                    if mode == 'isolation':
                        owned.exited.assert_called_once()
                        self.assertEqual(isolation.check_listeners.call_count, 2)
                        self.assertEqual(result['desktop_isolation']['picture'], picture)
                    elif mode == 'isolation-leak':
                        self.assertIn('guest inherited desktop descriptor', result['error'])
                    else:
                        self.assertIn('gpu-process', result['error'])
                tracker.finish.assert_called_once()
                cleanup.assert_called_once()
            persisted = json.loads((results / 'test/result.json').read_text())
            self.assertTrue(persisted['scratch_cleanup']['passed'])
            if mode == 'cleanup-failure':
                self.assertTrue(persisted['cleanup_errors'])
                self.assertFalse(persisted['passed'])
            self.assertFalse(any((self.root / 'tmp').iterdir()))

    def bundle(self):
        names = ['runtime/libcef.so', 'runtime/alloy_guest_host', 'runtime/alloy_guest_engine',
                 'runtime/alloy_guest_media_consumer', 'fixtures/source.mp4', 'fixtures/player.html',
                 'support/ark_media_test.py', 'run-guest-test']
        for name in names:
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(name)
        (self.root / 'support/bundle.json').write_text(json.dumps(dict(configuration='Release_Alloy')))
        names.append('support/bundle.json')
        (self.root / 'SHA256SUMS').write_text(''.join(runner.sha256(self.root / n) + '  ' + n + '\n' for n in names))

    def test_dry_run_launches_nothing_and_never_probes_hardware(self):
        self.bundle()
        with mock.patch.object(runner, 'preflight', side_effect=AssertionError('hardware probe')), \
             mock.patch.object(runner.subprocess, 'Popen', side_effect=AssertionError('program started')), \
             contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(runner.main(['--bundle', str(self.root), '--dry-run']), 0)

    def test_release_rejects_diagnostic_option_before_starting(self):
        self.bundle()
        with mock.patch.object(runner, 'wayland_session') as wayland:
            with self.assertRaisesRegex(runner.RunFailure, 'requires the Verify diagnostic bundle'):
                runner.main(['--bundle', str(self.root), '--interactive', '--media-diagnostics'])
            wayland.assert_not_called()

    def test_only_the_named_verify_diagnostic_flavor_is_recognized(self):
        for configuration, diagnostic_format, expected in (
                ('Release_Alloy', runner.DIAGNOSTIC_BUNDLE, False),
                ('Verify_Alloy', None, False),
                ('Verify_Alloy', runner.DIAGNOSTIC_BUNDLE, True)):
            self.assertIs(runner.is_diagnostic_bundle(dict(configuration=configuration,
                                                           diagnostic_format=diagnostic_format)), expected)

    def test_short_only_never_launches_sustained_or_claims_full_acceptance(self):
        self.bundle()
        gpu = dict(name='Test GPU', driver='test', node='/dev/dri/renderD128')
        result = dict(passed=True, status='PASS', checks={},
                      scratch_cleanup=dict(passed=True, leftovers=[], observed_owned={}))
        tracker = mock.Mock(owned={})
        tracker.finish.return_value = dict(passed=True, leftovers=[])
        with mock.patch.dict(os.environ), \
             mock.patch.object(runner, 'ScratchTracker', return_value=tracker), \
             mock.patch.object(runner, 'wayland_session', return_value=dict(wayland_display='wayland-0', xdg_runtime_dir='/run/user/1000')), \
             mock.patch.object(runner, 'preflight', return_value=dict(sink=self.sink(), gpu=gpu)) as preflight, \
             mock.patch.object(runner, 'run_stage', return_value=result) as stage, \
             mock.patch.object(runner.ctypes, 'CDLL') as libc, \
             contextlib.redirect_stdout(io.StringIO()):
            libc.return_value.prctl.return_value = 0
            self.assertEqual(runner.main(['--bundle', str(self.root), '--short-only', '--render-node', gpu['node']]), 0)
        stage.assert_called_once()
        self.assertEqual(stage.call_args.args[2:4], ('short', 60))
        folder = next(self.results.iterdir())
        self.assertEqual(preflight.call_args.kwargs['render_node'], gpu['node'])
        self.assertEqual(json.loads((folder / 'hardware.json').read_text())['gpu'], gpu)
        self.assertFalse((self.root / 'results').exists())
        self.assertFalse((self.root / 'tmp').exists())
        summary = json.loads((folder / 'summary.json').read_text())
        self.assertEqual(summary['gpu'], gpu)
        self.assertTrue(summary['passed'])
        self.assertEqual(summary['mode'], 'short-only')
        self.assertFalse(summary['full_acceptance'])

    def test_interactive_dispatches_without_running_acceptance(self):
        self.bundle()
        session = dict(wayland_display='wayland-0', xdg_runtime_dir='/run/user/1000')
        for args, url in ((['--interactive'], ''), (['--interactive', 'https://example.com/'], 'https://example.com/')):
            with self.subTest(args=args), \
                 mock.patch.object(runner, 'wayland_session', return_value=session), \
                 mock.patch.object(runner, 'interactive_session', return_value=0) as interactive, \
                 mock.patch.object(runner, 'run_stage') as stage:
                self.assertEqual(runner.main(['--bundle', str(self.root), '--render-node', '/dev/dri/renderD128', *args]), 0)
            stage.assert_not_called()
            interactive.assert_called_once()
            self.assertEqual(interactive.call_args.args[2:], (url, False, session))
            self.assertEqual(interactive.call_args.kwargs['render_node'], '/dev/dri/renderD128')
            self.assertEqual(interactive.call_args.args[1].parent, self.results)

    def test_gpu_interactive_reaches_window_loop_without_frame_receipts(self):
        fixtures = self.root / 'fixtures'
        fixtures.mkdir()
        (fixtures / 'interactive.html').touch()
        (self.root / 'SHA256SUMS').write_text('hash  fixtures/interactive.html\n')
        node = '/dev/dri/renderD128'
        hardware = dict(gpu=dict(node=node))
        prepared = dict(protection='data-writes-denied', media=True, gpu_pictures=True,
                        limits=json.dumps(dict(requested_render_node=node,
                                               render_device_exception=node + ' WRITE_FILE;')))
        for mode, url in (('local', ''), ('url', 'https://example.com/')):
            with self.subTest(mode=mode):
                results = self.root / mode
                results.mkdir()
                client = mock.Mock(events=[])
                def wait_for_receipt(kind, *args, **kwargs):
                    if kind == 'prepared':
                        return prepared
                    if kind not in ('configured', 'audio-state', 'clock', 'window-created'):
                        raise runner.RunFailure(f'No {kind} receipt in interactive mode')
                    return {}

                client.wait.side_effect = wait_for_receipt
                client.pump.side_effect = lambda: client.events.extend([
                    dict(event='click-started'), dict(event='click-timing', microseconds=2000),
                    dict(event='window-closed')])
                private = dict.fromkeys(('HOME', 'TMPDIR', 'XDG_CONFIG_HOME', 'PULSE_SERVER'), '/unused')
                with mock.patch.object(runner, 'verify_bundle'), \
                     mock.patch.object(runner, 'FixtureServer', return_value=mock.Mock(server_port=12345)), \
                     mock.patch.object(runner, 'environment', return_value=private), \
                     mock.patch.object(runner, 'preflight', return_value=hardware), \
                     mock.patch.object(runner, 'verify_audio_route') as route, \
                     mock.patch.object(runner, 'MediaClient', return_value=client) as launch, \
                     mock.patch.object(runner, 'ctypes') as libc, \
                     mock.patch.object(runner, 'cleanup_children', return_value=dict(remaining_pids=[])), \
                     contextlib.redirect_stdout(io.StringIO()) as output:
                    libc.CDLL.return_value.prctl.return_value = 0
                    client.attach_mock(route, 'route')
                    status = runner.interactive_session(self.root, results, url, False,
                                                        dict(xdg_runtime_dir='/unused'))
                self.assertEqual(status, 0, output.getvalue())
                self.assertIn(node, launch.call_args.args[3])
                self.assertEqual(client.mock_calls[-7:], [
                    mock.call.command(mock.ANY, 'interactive-ready', mock.ANY),
                    mock.call.route(client.process.pid, hardware),
                    mock.call.command(mock.ANY, 'navigate-queued', mock.ANY),
                    mock.call.wait('window-created'), mock.call.pump(), mock.call.finish(), mock.call.close()])
                summary = json.loads((results / 'summary.json').read_text())
                self.assertEqual((summary['ended'], summary['clicks'], summary['samples']), ('window closed', 1, 1))

    def test_checksum_failure_stops_before_execution(self):
        self.bundle()
        (self.root / 'runtime/libcef.so').write_text('different')
        with self.assertRaisesRegex(runner.RunFailure, 'Checksum mismatch'):
            runner.verify_bundle(self.root)

    def test_preflight_failure_is_saved_with_cleanup_and_overall_failure(self):
        self.bundle()
        output = io.StringIO()
        tracker = mock.Mock(owned={})
        tracker.finish.return_value = dict(passed=True, leftovers=[])
        with mock.patch.dict(os.environ), \
             mock.patch.object(runner, 'ScratchTracker', return_value=tracker), \
             mock.patch.object(runner, 'wayland_session', return_value=dict(wayland_display='wayland-0', xdg_runtime_dir='/run/user/1000')), \
             mock.patch.object(runner, 'preflight', side_effect=runner.RunFailure('missing FFmpeg')), \
             contextlib.redirect_stdout(output):
            self.assertEqual(runner.main(['--bundle', str(self.root)]), 1)
        result = next(self.results.iterdir())
        self.assertFalse(json.loads((result / 'summary.json').read_text())['passed'])
        self.assertTrue(json.loads((result / 'scratch-cleanup.json').read_text())['passed'])
        self.assertEqual(json.loads((result / 'preflight-failure.json').read_text())['error'], 'missing FFmpeg')
        self.assertIn('Overall', output.getvalue())

    def test_verify_cannot_escape_bundle(self):
        self.bundle()
        with (self.root / 'SHA256SUMS').open('a') as stream:
            stream.write('0' * 64 + '  ../outside\n')
        with self.assertRaisesRegex(runner.RunFailure, 'Invalid bundle manifest'):
            runner.verify_bundle(self.root)

    def test_cleanup_keeps_results_and_fixtures(self):
        self.bundle()
        (self.root / 'results').mkdir()
        result = self.root / 'results/result.json'
        result.write_text('keep')
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(runner.main(['--bundle', str(self.root), '--cleanup']), 0)
        self.assertFalse((self.root / 'runtime').exists())
        self.assertEqual(result.read_text(), 'keep')
        self.assertTrue((self.root / 'fixtures/source.mp4').exists())

    def test_cleanup_refuses_symlinked_runtime(self):
        target = self.root / 'other'
        target.mkdir()
        (self.root / 'runtime').symlink_to(target, target_is_directory=True)
        with self.assertRaises(runner.RunFailure):
            runner.main(['--bundle', str(self.root), '--cleanup'])
        self.assertTrue(target.exists())

    def gate_values(self):
        state = dict(presentation_delay_us=0, source_audio_frames=480, playback_source_audio_frames=480,
                     timestamp_gap_frames=0, video_gaps=0, audio_gaps=0, encoded=True, muxed=True, failed=False)
        av = dict(pairs=900, max_abs_offset_us=40000, drift_change_us=-20000, observed_span_seconds=1800)
        return dict(seconds=1800, state=state, live=dict(av=av.copy()),
                    recording=dict(audio_frames=480, av=av.copy()), inputs=dict(p95_us=50000, samples=100),
                     rates=dict(delivery=59, presentation=59, recording=59), observed=480, pts_verified=True,
                     input_order=True)

    def test_exact_thresholds_pass(self):
        self.assertTrue(all(runner.gate_checks(**self.gate_values()).values()))

    def test_recorded_offset_and_drift_do_not_fail_passing_live_av(self):
        for key, value in [('max_abs_offset_us', 43000), ('drift_change_us', -21000)]:
            with self.subTest(key=key):
                data = self.gate_values()
                data['recording']['av'][key] = value
                self.assertEqual(runner.check_status(runner.gate_checks(**data)), 'PASS')

    def assess_live_cues(self, *, missing_time=None, with_receipts=False):
        app = self.root / 'app'
        app.mkdir()
        state = dict(self.gate_values()['state'], audio_base_us=0, audio_frames=13*48000,
                     video_frames=1, video_base_us=0, audio_admission_base_us=0)
        (app / 'result.json').write_text(json.dumps(state))
        pictures = []
        pcm = array('f', [0]) * (13 * 48000 * 2)
        for cue in range(6):
            flash = 1_500_000 + cue * 2_000_000
            picture = dict(app_us=flash, reference_app_us=flash - 10_000, reference_us=flash,
                           numbered=True, number=30 + 120 * cue, flash=True, mapping_uncertainty_us=1)
            pictures.extend([picture, dict(picture, app_us=flash + 20_000, flash=False)])
            onset = (flash - 1_000_000 + (621_000 if cue == 4 else 0)) * 48000 // 1_000_000
            tones = numbered_av.cue_frequencies(cue)
            for i in range(-7000, -150):
                pcm[(onset + i) * 2] = sum(.026 * math.sin(2 * math.pi * f * i / 48000) for f in tones)
            pcm[onset * 2] = .3
        intervals = [(1_000_000, 14_000_000)]
        if missing_time is not None:
            # The readback failure lands one microsecond after INVALID ends.
            intervals = [(1_000_000, missing_time - 500_001), (missing_time - 1, 14_000_000)]
            pictures.append(dict(app_us=missing_time, reference_app_us=missing_time - 8,
                                 reference_us=missing_time - 8, mapping_uncertainty_us=1,
                                 identity_missing=True))
            pictures.sort(key=lambda row: row['app_us'])
        (app / 'presented.jsonl').write_text(''.join(json.dumps(row) + '\n' for row in pictures))
        monitor = dict(first_app_us=1_000_000, first_sample=0, frames=13*48000,
                       sink_input=42, sink_index=1, monitor_source_index=7, latency_us=0, sink_us=0)
        (app / 'monitor.jsonl').write_text(json.dumps(monitor))
        (app / 'recorded.jsonl').touch()
        (app / 'monitor.f32').write_bytes(pcm.tobytes())
        events = [dict(event='frame', numbered=True, number=750), dict(event='pcm', frames=480)]
        if with_receipts:
            self.write_assessment_receipts(state, events, [dict(number=750)], pictures, [monitor])
        collection = dict(valid_intervals=intervals, valid_seconds=12.5 if missing_time else 13,
                          input_valid_intervals=[], end_app_us=14_000_000)
        # Both recorded endpoints omit cue 4: the remaining matches do not
        # make it a continuous recording.
        recorded_cues = [(cue, 2 * cue) for cue in (0, 1, 2, 3, 5, 6)]
        recording = dict(decoded_frames=1, audio_frames=480, **analyze.read_av_metric(
            numbered_av.pair_cues, recorded_cues, recorded_cues, (0, 14)))
        with mock.patch.object(analyze, 'recording', return_value=recording), \
             mock.patch.object(analyze, 'observe_recorded_video',
                               return_value=analyze.RecordedVideo({}, [(750, 0., True)])), \
             mock.patch.object(runner, 'capture', return_value='{"streams": [{"time_base": "1/1000"}]}'), \
             mock.patch.object(runner.mux_timing, 'check_frames', return_value=0), \
             mock.patch('guest_test_support.media.endpoints.export',
                        return_value=dict(valid_presentation=dict(samples=0), valid_order_failed=False)):
            return runner.assessment(self.root, events, 8, analyze, dict(valid=True), collection)

    def test_assessment_grades_a_621ms_matching_cue_as_failure(self):
        result = self.assess_live_cues(with_receipts=True)
        self.assertEqual(result['live_av']['cue_ids'], [3, 4, 5])
        self.assertAlmostEqual(result['live_av']['max_abs_offset_us'], 621_000)
        self.assertIs(result['checks']['live_av'], False)
        self.assertEqual(result['status'], 'FAIL')
        self.assertEqual([cue for cue, _ in result['live_av_cues']['flash_cues']], list(range(6)))
        self.assertEqual([cue for cue, _ in result['live_av_cues']['beep_cues']], list(range(6)))

    def test_assessment_is_invalid_when_grading_receipts_are_missing(self):
        result = self.assess_live_cues()
        self.assertEqual(result['status'], 'INVALID')
        self.assertIn('receipt', result['invalid_reason'])
        self.assertIsNone(result['checks']['audio_preserved'])

    def test_assessment_reports_missing_identity_just_after_invalid_interval(self):
        missing_time = 6_750_001
        result = self.assess_live_cues(missing_time=missing_time, with_receipts=True)
        self.assertEqual(result['live_av']['cue_ids'], [3, 4, 5])
        self.assertIs(result['checks']['live_av'], False)
        self.assertEqual(result['identity_missing_count'], 1)
        self.assertEqual(result['identity_missing_app_us'], [missing_time])
        self.assertEqual(result['live_av_cues']['ticks'], 13)
        self.assertEqual(result['source_reference_presentation']['presentations'], 13)
        self.assertEqual(result['source_reference_presentation']['min_reference_margin_us'], 7)
        self.assertAlmostEqual(result['rates']['presentation'], 3 / 12.5)
        self.assertIsNone(result['recorded_av'])
        self.assertIn('missing or out-of-order cue IDs', result['recorded_av_error'])

    def test_packaged_fixture_decodes_numbered_picture_and_waveform_cues(self):
        fixture = ark_fixture(self.root, seconds=3)
        (self.root / 'recording.mkv').symlink_to(fixture)
        result = analyze.recording(self.root, numbered_cues=True, allow_partial=True)
        self.assertEqual([cue for cue, _ in result['flash_cues']], [0, 1])
        self.assertEqual([cue for cue, _ in result['beep_cues']], [0, 1])

    def test_missing_cue_or_a_large_offset_fails_even_without_three_pairs(self):
        self.assertIsNone(runner.live_av_passed(dict(av=None), True))
        for key in ('missing_beep_ids', 'missing_flash_ids'):
            self.assertIs(runner.live_av_passed(dict(av=None, **{key: [7]}), True), False)
        self.assertIs(runner.live_av_passed(dict(av=dict(pairs=1, max_abs_offset_us=2_125_000)), True), False)
        self.assertIsNone(runner.live_av_passed(dict(av=dict(pairs=1, max_abs_offset_us=20000)), True))

    def test_live_av_input_rate_and_probes_fail_independently(self):
        base = self.gate_values()
        cases = [('max_abs_offset_us', 40001, 'live_av'),
                 ('drift_change_us', -20001, 'live_drift')]
        for key, value, check in cases:
            with self.subTest(check=check):
                data = copy.deepcopy(base)
                data['live']['av'][key] = value
                checks = runner.gate_checks(**data)
                self.assertIs(checks[check], False)
                self.assertEqual(runner.check_status(checks), 'FAIL')
        data = copy.deepcopy(base)
        data['inputs']['p95_us'] = 50001
        self.assertTrue(runner.gate_checks(**data)['input_order'])
        data['input_order'] = False
        self.assertFalse(runner.gate_checks(**data)['input_order'])
        data['input_order'] = True
        data['inputs'].update(p95_us=50000, samples=99)
        self.assertFalse(runner.gate_checks(**data)['input_probes'])
        data = copy.deepcopy(base)
        data['rates']['recording'] = 58.999
        self.assertFalse(runner.gate_checks(**data)['rates'])

    def test_short_run_does_not_claim_full_duration_or_probe_gate(self):
        data = self.gate_values()
        data['seconds'] = 60
        checks = runner.gate_checks(**data)
        self.assertNotIn('duration', checks)
        self.assertNotIn('input_probes', checks)

    def test_short_probe_count_that_cannot_fit_is_rejected_before_state_access(self):
        args = ['--bundle', str(self.root), '--input-probes']
        with mock.patch.object(runner, 'state_directory', side_effect=RuntimeError('state access')) as state:
            with self.assertRaisesRegex(runner.RunFailure, 'at most 304 probes'):
                runner.main([*args, '305'])
            state.assert_not_called()
            with self.assertRaisesRegex(RuntimeError, 'state access'):
                runner.main([*args, '304'])
            state.assert_called_once()

    def test_missing_session_message_is_exact_and_starts_no_work(self):
        output = io.StringIO()
        home = self.state / 'home'
        with mock.patch.dict(os.environ, {'HOME': str(home), 'XDG_STATE_HOME': str(self.state)}, clear=True), \
             mock.patch.object(runner, 'preflight', side_effect=AssertionError('preflight started')), \
             mock.patch.object(runner.subprocess, 'Popen', side_effect=AssertionError('process started')), \
             contextlib.redirect_stdout(output):
            self.assertEqual(runner.main(['--bundle', str(self.root)]), 1)
        self.assertEqual(output.getvalue(), 'Run this from your Wayland desktop session.\n')
        self.assertFalse((self.root / 'results').exists())
        self.assertFalse((home / '.local/state').exists())
        self.assertTrue((self.state / 'alloy-guest-test/.run.lock').is_file())

    def test_evidence_write_failure_restores_interrupt_in_both_modes(self):
        previous = signal.getsignal(signal.SIGINT)
        self.addCleanup(signal.signal, signal.SIGINT, previous)
        signal.signal(signal.SIGINT, signal.default_int_handler)
        for mode, filename in [('stage', 'source-receipts.json'), ('interactive', 'summary.json')]:
            with self.subTest(mode=mode):
                signal.signal(signal.SIGINT, signal.default_int_handler)

                def fail_save(path, _):
                    self.assertEqual(path.name, filename)
                    self.assertIs(signal.getsignal(signal.SIGINT), signal.SIG_IGN)
                    raise OSError('evidence unavailable')

                with mock.patch.object(runner, 'ScratchTracker') as tracker, \
                     mock.patch.object(runner, 'verify_bundle', side_effect=OSError('stop startup')), \
                     mock.patch.object(runner, 'environment', side_effect=OSError('stop startup')), \
                     mock.patch.object(runner, 'cleanup_children', return_value=dict(passed=True, remaining_pids=[])), \
                     mock.patch.object(runner, 'save', side_effect=fail_save), contextlib.redirect_stdout(io.StringIO()):
                    tracker.return_value.finish.return_value = dict(passed=True, leftovers=[])
                    with self.assertRaisesRegex(OSError, 'evidence unavailable'):
                        if mode == 'stage':
                            runner.run_stage(self.root, self.root, 'short', 60, {}, mock.Mock())
                        else:
                            runner.interactive_session(self.root, self.root, '', False, {})
                self.assertIs(signal.getsignal(signal.SIGINT), signal.default_int_handler)

    def write_assessment_receipts(self, state, events, recordings, pictures=(), monitor=()):
        write_receipts(self.root / receipts.NAME, [
            *events, dict(state, event='player-result'),
            dict(event='pcm-submission', source_frames=state['playback_source_audio_frames']),
            *(dict(row, event='recorded-picture') for row in recordings),
            *(dict(row, event='presented-picture') for row in pictures),
            *(dict(row, event='monitor-sample') for row in monitor),
            dict(event='finished', ok=True)])

    def test_semantically_missing_receipts_are_invalid_before_grading(self):
        state = dict(self.gate_values()['state'], video_frames=1)
        pcm = dict(event='pcm', frames=480)
        rows = [pcm, dict(event='recorded-picture', number=300), dict(event='pcm-submission', source_frames=480)]
        for i, message in enumerate(('PCM grading receipts', 'Encoded-picture', 'pcm-submission')):
            with self.subTest(message=message):
                write_receipts(self.root / receipts.NAME, rows[:i] + rows[i+1:] + [
                    dict(state, event='player-result'), dict(event='finished', ok=True)])
                result = runner.assessment(self.root, rows, 1, analyze, {'valid': True})
                self.assertEqual(result['status'], 'INVALID')
                self.assertIn(message, result['receipt_error'])
                self.assertIsNone(result['checks']['audio_preserved'])

    def test_bad_receipt_frame_counts_are_invalid_before_grading(self):
        state = dict(self.gate_values()['state'], video_frames=0, event='player-result')
        pcm = dict(event='pcm', frames=480)
        submission = dict(event='pcm-submission', source_frames=480)
        end = dict(event='finished', ok=True)
        for rows, invalid_key in (
            ([pcm, dict(event='pcm-submission')], 'source_frames'),
            ([pcm, submission, dict(event='playback-shed', shed_frames='0')], 'shed_frames'),
            ([dict(pcm, frames=True), submission], 'frames'),
            ([dict(pcm, frames=-1), submission], 'frames'),
        ):
            with self.subTest(rows=rows):
                write_receipts(self.root / receipts.NAME, [*rows, state, end])
                result = runner.assessment(self.root, [], 1, analyze, {'valid': True})
                self.assertEqual(result['status'], 'INVALID')
                self.assertIn(invalid_key, result['receipt_error'])
                self.assertIsNone(result['checks']['audio_preserved'])

    def test_receipt_error_does_not_hide_stage_cleanup_failure(self):
        for name, clean in [('short', True), ('sustained', False)]:
            with self.subTest(clean=clean), \
                 mock.patch.object(runner, 'ScratchTracker') as tracker, \
                 mock.patch.object(runner, 'environment', side_effect=receipts.ReceiptError('missing receipts')), \
                 mock.patch.object(runner, 'cleanup_children', return_value=dict(passed=clean, remaining_pids=[])), \
                 contextlib.redirect_stdout(io.StringIO()):
                tracker.return_value.finish.return_value = dict(passed=True, leftovers=[])
                result = runner.run_stage(self.root, self.root, name, 60, {}, mock.Mock())
                self.assertEqual(result['status'], 'INVALID' if clean else 'FAIL')
                self.assertEqual(result['receipt_error'], 'missing receipts')
                self.assertFalse(result['passed'])

    def test_receipt_disk_budget_includes_both_retained_load_phases(self):
        seconds = 10_000
        phase_bytes = receipts.HEADER.size + receipts.RECORD_SIZE * receipts.capacity(2 * (seconds + 10))
        stages = [(name, seconds) for name in ('idle', 'display-only', 'full')]
        self.assertEqual(runner.receipt_disk_budget(stages, desktop_impact_mode=True), 2 * phase_bytes)
        short = receipts.HEADER.size + receipts.RECORD_SIZE * receipts.capacity(runner.SHORT_STAGE_WALL_CAP)
        self.assertEqual(runner.receipt_disk_budget([('short', 60)]), short)
        self.assertGreater(runner.receipt_disk_budget([('short', 60), ('sustained', 1800)]), short)

    def assess_numbered_frames(self, *, decode_error=None):
        app = self.root / 'app'
        app.mkdir()
        values = self.gate_values()
        ids = [300, None, *range(301, 361)]
        state = dict(values['state'], video_frames=len(ids), video_base_us=0, audio_admission_base_us=0)
        (app / 'result.json').write_text(json.dumps(state))
        events = [dict(event='prepared', gpu_pictures=True), dict(event='pcm', frames=480)]
        events.extend(dict(event='frame', numbered=True, number=n, gpu=n < 330) for n in range(300, 361))
        # Duplicates and unnumbered pictures do not contribute to delivery.
        events.extend([dict(event='frame', numbered=True, number=300, gpu=False),
                       dict(event='frame', numbered=False, number=299, gpu=True)])
        self.write_assessment_receipts(state, events, [dict(number=n) for n in ids])
        raw = b''.join((n or 0).to_bytes(2, 'little') + bytes(254) for n in ids)
        timing = dict(streams=[dict(time_base='1/1000')], frames=[
            dict(pts=i * 10, best_effort_timestamp_time=str(i / 100)) for i in range(len(ids))])

        def media_command(command, **kwargs):
            if command[0] == 'ffmpeg' and '0:v:0' in command:
                log = kwargs.get('stderr')
                if hasattr(log, 'write'):
                    log.write(b'decoder diagnostic\n')
                    if decode_error:
                        raise decode_error
                output = raw
            elif command[0] == 'ffmpeg' and '0:a:0' in command:
                output = bytes(480 * 8)
            elif command[0] == 'ffprobe' and '-show_frames' in command:
                output = json.dumps(timing).encode()
            elif command[0] == 'ffprobe' and 'a:0' in command:
                output = b'{"streams":[{"start_time":"0"}]}'
            elif command[0] == 'ffprobe' and command[-1] == str(app / 'video.mkv'):
                output = b'{"streams":[{"time_base":"1/90000"}]}'
            else:
                self.fail(f'Unexpected media command: {command}')
            return subprocess.CompletedProcess(command, 0, stdout=output)

        with mock.patch.object(runner.subprocess, 'run', side_effect=media_command) as media, \
             mock.patch.object(runner.mux_timing, 'marker_id',
                               side_effect=lambda p: int.from_bytes(p[:2], 'little') or None), \
             mock.patch.object(runner.mux_timing, 'check_frames', return_value=0) as grade, \
             mock.patch('guest_test_support.media.endpoints.export', return_value={
                 'valid_presentation': {'samples': 0}, 'valid_order_failed': False}):
            result = runner.assessment(self.root, events, 1, analyze, {'valid': False})
        commands = [call.args[0] for call in media.call_args_list]
        self.assertEqual(sum(c[0] == 'ffmpeg' and '0:v:0' in c for c in commands), 1)
        self.assertEqual(sum(c[0] == 'ffprobe' and '-show_frames' in c for c in commands), 1)
        self.assertEqual(sum(c[0] == 'ffprobe' and c[-1] == str(app / 'video.mkv') for c in commands), 1)
        self.assertEqual((self.root / 'rate-decode.log').read_bytes(), b'decoder diagnostic\n')
        actual_ids, _, actual_timing, encoder_base, _, _ = grade.call_args.args
        self.assertEqual(actual_ids, ids)
        self.assertEqual(actual_timing, timing)
        self.assertEqual(encoder_base, '1/90000')
        return result

    def test_decode_timeout_prevents_assessment(self):
        with self.assertRaisesRegex(runner.RunFailure, 'Recording picture decode timed out'):
            self.assess_numbered_frames(decode_error=subprocess.TimeoutExpired('ffmpeg', 1800))
        self.assertEqual((self.root / 'rate-decode.log').read_bytes(), b'decoder diagnostic\n')

    def test_numbered_cpu_fallback_counts_toward_delivery_after_gpu_startup(self):
        result = self.assess_numbered_frames()
        self.assertEqual(result['rates']['delivery'], 60)
        self.assertTrue(result['checks']['delivery_rate'])

    def test_relative_and_absolute_session_sockets_preserve_environment_values(self):
        with socket.socket(socket.AF_UNIX) as server:
            server.bind(str(self.root / 'desktop'))
            for name in ('desktop', str(self.root / 'desktop')):
                session = runner.wayland_session(dict(WAYLAND_DISPLAY=name, XDG_RUNTIME_DIR=str(self.root)))
                self.assertEqual(session['wayland_display'], name)
                self.assertEqual(session['xdg_runtime_dir'], str(self.root))
                self.assertEqual(session['wayland_socket'], str(self.root / 'desktop'))

    def test_non_socket_session_refuses_without_connecting(self):
        (self.root / 'desktop').touch()
        with self.assertRaisesRegex(runner.RunFailure, '^Run this from your Wayland desktop session.$'):
            runner.wayland_session(dict(WAYLAND_DISPLAY='desktop', XDG_RUNTIME_DIR=str(self.root)))

    def test_invalid_visibility_is_not_a_silent_pass_or_failure(self):
        data = self.gate_values()
        data.update(live=None, inputs=None, visibility_valid=False)
        checks = runner.gate_checks(**data)
        for key in ('live_av', 'live_drift', 'input_order', 'input_probes', 'presentation_rate', 'duration', 'rates'):
            self.assertIsNone(checks[key], key)
        self.assertTrue(checks['recorded_duration'])
        self.assertTrue(checks['audio_preserved'])
        data['rates']['recording'] = 58
        self.assertFalse(runner.gate_checks(**data)['recording_rate'])

    def test_audio_preserved_reconciles_only_declared_live_cuts(self):
        data = self.gate_values()
        data['state'].update(playback_source_audio_frames=420, playback_live_shed_frames=60)
        self.assertTrue(runner.gate_checks(**data)['audio_preserved'])
        data['state']['playback_live_shed_frames'] = 59
        self.assertFalse(runner.gate_checks(**data)['audio_preserved'])
        data['state']['playback_live_shed_frames'] = 60
        data['recording']['audio_frames'] -= 1
        self.assertFalse(runner.gate_checks(**data)['audio_preserved'])

    def test_recording_duration_remains_gradable_without_live_av(self):
        data = self.gate_values()
        for visibility_valid in (False, True):
            with self.subTest(visibility_valid=visibility_valid):
                data.update(live=None, inputs=None, visibility_valid=visibility_valid)
                data['recording']['av']['observed_span_seconds'] = 1799
                checks = runner.gate_checks(**data)
                self.assertIs(checks.get('recorded_duration'), False)
                self.assertEqual(runner.check_status(checks), 'FAIL')
                data['recording']['av']['observed_span_seconds'] = 1800
                checks = runner.gate_checks(**data)
                self.assertIs(checks['recorded_duration'], True)
                self.assertIsNone(checks['duration'])

    def test_invalid_stages_remain_invalid_in_summary_and_exit_nonzero(self):
        self.bundle()
        result = dict(passed=False, status='INVALID', checks={'live_av': None},
                      scratch_cleanup=dict(passed=True, leftovers=[], observed_owned={}))
        output = io.StringIO()
        tracker = mock.Mock(owned={})
        tracker.finish.return_value = dict(passed=True, leftovers=[])
        with mock.patch.dict(os.environ), \
             mock.patch.object(runner, 'ScratchTracker', return_value=tracker), \
             mock.patch.object(runner, 'wayland_session', return_value=dict(wayland_display='wayland-0', xdg_runtime_dir='/run/user/1000')), \
             mock.patch.object(runner, 'preflight', return_value=dict(sink=self.sink())), \
             mock.patch.object(runner, 'run_stage', return_value=result), \
             mock.patch.object(runner.ctypes, 'CDLL') as libc, \
             contextlib.redirect_stdout(output):
            libc.return_value.prctl.return_value = 0
            self.assertEqual(runner.main(['--bundle', str(self.root)]), 1)
        folder = next(self.results.iterdir())
        summary = json.loads((folder / 'summary.json').read_text())
        self.assertEqual(summary['status'], 'INVALID')
        self.assertFalse(summary['passed'])
        self.assertIn('INVALID', output.getvalue())


class VisibilityTests(unittest.TestCase):
    def test_live_warning_runs_before_callbacks_resume_and_is_not_repeated(self):
        messages = []
        live = visibility.LiveWarning(messages.append)
        live.observe(dict(event='surface-commit', app_us=1000000))
        live.observe(dict(event='frame-callback', app_us=1016667))
        live.observe(dict(event='presentation-feedback', app_us=1016700))
        live.check(1050000)
        self.assertEqual(messages, [])
        live.check(1300000)
        live.check(2300000)
        self.assertEqual(len(messages), 1)
        self.assertIn('Window hidden: keep it visible', messages[0])
        live.observe(dict(event='frame-callback', app_us=2300000))
        live.check(2300000)
        self.assertEqual(len(messages), 1)  # Throttled callback alone is not recovery.
        live.observe(dict(event='presentation-feedback', app_us=2300000))
        live.check(2300000)
        self.assertEqual(len(messages), 2)
        self.assertIn('remain INVALID', messages[1])
        live.observe(dict(event='window-end', app_us=2300001))
        live.check(9000000)
        self.assertEqual(len(messages), 2)

    def test_live_warning_waits_for_surface_and_catches_missing_first_feedback(self):
        messages = []
        live = visibility.LiveWarning(messages.append)
        live.check(9000000)
        self.assertEqual(messages, [])
        live.observe(dict(event='surface-commit', app_us=9000000))
        live.check(9250001)
        self.assertEqual(len(messages), 1)

    def events(self, count=60):
        result = [dict(event='presentation-clock', app_us=1, clock_id=1, compatible=True),
                  dict(event='output-mode', app_us=2, output=1, width=3840, height=2160, refresh_millihz=144000),
                  dict(event='output-mode', app_us=3, output=2, width=1920, height=1080, refresh_millihz=60000)]
        for index in range(count):
            submitted = 1000000 + index * 16667
            result.extend([dict(event='surface-commit', app_us=submitted, commit=index + 1, number=index),
                dict(event='frame-callback', app_us=submitted + 16667, commit=index + 1),
                dict(event='presentation-feedback', app_us=submitted + 16700, commit=index + 1,
                     submitted_app_us=submitted, presented_app_us=submitted + 16000, number=index,
                     raw_ns=(submitted + 16000) * 1000, refresh_ns=16666667, flags=7, output=2,
                     sequence=index + 1, mapping_uncertainty_us=1)])
        result.append(dict(event='window-end', app_us=result[-1]['app_us'] + 1000))
        return sorted(result, key=lambda e: e['app_us'])

    def test_normal_feedback_uses_synchronized_output_not_first_monitor(self):
        check = visibility.inspect(self.events())
        self.assertTrue(check['valid'], check)
        self.assertEqual(check['outputs'][0]['refresh_hz'], 60)
        self.assertEqual(check['outputs'][0]['output'], 2)
        self.assertEqual(check['presentation_feedback']['count'], 60)

    def test_stopped_callbacks_mark_the_actual_tail_invalid(self):
        events = self.events()
        cutoff = 1500000
        events = [e for e in events if e['event'] != 'frame-callback' or e['app_us'] < cutoff]
        check = visibility.inspect(events)
        self.assertFalse(check['valid'])
        interval = check['invalid_intervals'][-1]
        self.assertLess(interval['start_app_us'], cutoff)
        self.assertEqual(interval['end_app_us'], events[-1]['app_us'])

    def test_abrupt_exit_keeps_the_unobserved_tail_instead_of_stopping_at_last_event(self):
        events = [e for e in self.events() if e['event'] != 'window-end']
        boundary = events[-1]['app_us'] + 2000000
        check = visibility.inspect(events, observation_end_app_us=boundary)
        self.assertEqual(check['status'], 'INVALID')
        self.assertEqual(check['end_boundary'], 'observer-end')
        self.assertEqual(check['invalid_intervals'][-1]['end_app_us'], boundary)

    def test_empty_startup_log_cannot_invent_an_uptime_long_visibility_interval(self):
        check = visibility.inspect([], observation_end_app_us=90000000000)
        self.assertEqual(check['status'], 'INVALID')
        self.assertEqual(check['observation_app_us'], [90000000000, 90000000000])

    def test_throttled_callbacks_are_invalid_not_59fps_failure(self):
        events = [e for e in self.events(count=180) if e['event'] != 'frame-callback' or e['commit'] % 2 == 0]
        check = visibility.inspect(events)
        self.assertEqual(check['status'], 'INVALID')
        self.assertTrue(any('throttled' in i['reason'] for i in check['invalid_intervals']))

    def test_high_refresh_half_rate_callbacks_are_also_throttled(self):
        events = self.events(count=180)
        for e in events:
            if e['event'] == 'output-mode' and e['output'] == 2:
                e['refresh_millihz'] = 120000
            elif e['event'] == 'presentation-feedback':
                e['refresh_ns'] = 8333333
        self.assertTrue(any('throttled' in i['reason'] for i in visibility.inspect(events)['invalid_intervals']))

    def test_missing_feedback_does_not_use_commit_time_as_presentation(self):
        events = [e for e in self.events() if e['event'] != 'presentation-feedback']
        check = visibility.inspect(events)
        self.assertFalse(check['valid'])
        self.assertEqual(check['presentation_feedback']['count'], 0)

    def test_discarded_picture_does_not_invalidate_otherwise_healthy_cadence(self):
        events = self.events()
        row = next(e for e in events if e['event'] == 'presentation-feedback')
        row['event'] = 'presentation-discarded'
        check = visibility.inspect(events)
        self.assertTrue(check['valid'])
        self.assertEqual(check['presentation_feedback']['count'], 59)
        self.assertEqual(check['presentation_feedback']['discarded'], 1)

    def test_brief_pending_feedback_at_normal_close_is_recorded_not_fabricated(self):
        events = self.events()
        events.append(dict(event='feedback-pending', app_us=events[-1]['app_us'], commit=61))
        check = visibility.inspect(events)
        self.assertTrue(check['valid'])
        self.assertEqual(check['presentation_feedback']['pending_at_close'], 1)

    def test_unknown_refresh_and_clock_cannot_pass(self):
        events = self.events()
        for e in events:
            if e['event'] == 'output-mode':
                e['refresh_millihz'] = 0
            if e['event'] == 'presentation-clock':
                e['compatible'] = False
        self.assertFalse(visibility.inspect(events)['valid'])


if __name__ == '__main__':
    unittest.main()
