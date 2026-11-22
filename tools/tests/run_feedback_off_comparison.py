#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Compare feedback-off click-to-commit against a retained fae636b runtime.

Runs only in alloy-gm-m4, on its private Weston/Pulse CPU display route. This
is a relative regression check, never a physical-screen latency or A/V pass.
Alternating repeated controls supply the observed p95 noise range; no fixed
latency allowance is subtracted from either endpoint.
"""
import argparse
import ctypes
import hashlib
import http.server
import json
import os
from pathlib import Path
import socket
import statistics
import subprocess
import sys
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import ark_media_test as runner
from guest_test_support.media import analyze, endpoints, visibility
from guest_test_support.media.devices import AudioService
from guest_test_support.media.generate import generate
from guest_media_probe import Handler


def compare(baseline, candidate):
    controls = [row['commit']['p95_us'] for row in baseline]
    treatments = [row['commit']['p95_us'] for row in candidate]
    noise = max(controls) - min(controls)
    delta = statistics.median(treatments) - statistics.median(controls)
    return dict(passed=delta <= noise, baseline_p95_us=controls,
                candidate_p95_us=treatments, median_delta_us=delta,
                observed_control_noise_us=noise,
                scope='Relative click-to-commit only; not physical or A/V acceptance')


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def run_case(runtime, root, source, probes, native_timing=False):
    root.mkdir(parents=True)
    private = root / 'private'
    private.mkdir()
    wayland = root / 'wayland'
    wayland.mkdir(mode=0o700)
    env = runner.environment(private, runtime, dict(audio_server='unix:/unused', sink=dict(name='alloy_app'),
        xdg_runtime_dir=str(wayland), wayland_display='w'))
    config = root / 'weston.ini'
    config.write_text('[core]\nrepaint-window=16\n')
    compositor = audio = client = server = None
    scratch = runner.ScratchTracker(os.getpid())
    result = dict(passed=False, runtime=str(runtime), native_frame_timing=native_timing)
    with (root / 'compositor.log').open('wb') as output:
        try:
            audio = AudioService(root / 'audio', env)
            env['PULSE_SERVER'] = audio.server
            compositor = subprocess.Popen(['weston', '--backend=headless', '--renderer=pixman',
                '--width=1280', '--height=720', '--idle-time=0', '--config=' + str(config),
                '--socket=w', '--shell=kiosk'], env=env, stdout=output, stderr=subprocess.STDOUT)
            deadline = time.monotonic() + 20
            while not (wayland / 'w').exists():
                assert compositor.poll() is None and time.monotonic() < deadline
                time.sleep(.02)
            server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
            server.video = source
            server.lock = threading.Lock()
            server.receipts = []
            threading.Thread(target=server.serve_forever, daemon=True).start()
            client = runner.MediaClient(runtime, root, env,
                ['--wayland-window'] + (['--native-frame-timing'] if native_timing else []), scratch)
            prepared = client.wait('prepared')
            assert prepared['protection'] == 'data-writes-denied' and prepared['media']
            client.wait('configured', lambda row: row['generation'] >= 2)
            client.wait('clock', lambda row: row['generation'] > 0)
            client.command('record ' + str(root / 'app'), 'recording', lambda row: row['ok'])
            client.send(f'navigate http://127.0.0.1:{server.server_port}/player.html')
            client.wait('load', lambda row: row['status'] == 200)
            client.command('click 960 540', 'click-queued')
            client.wait('title', lambda row: row['title'] == 'M4_MEDIA_PLAYING')
            client.wait('frame', lambda row: row['numbered'])
            client.wait('pcm', lambda row: row['peak'] > .1)
            client.run_started_us = time.monotonic_ns() // 1000
            client.wait('presentation-feedback')
            start = sync = time.monotonic()
            click = start + 5
            sent = 0
            pending = None
            while sent < probes or pending is not None:
                now = time.monotonic()
                if now >= sync:
                    client.send('clock')
                    sync = now + 1
                if pending is None and sent < probes and now >= click:
                    after = len(client.events)
                    queued = client.command('click 104 48', 'click-queued')
                    sent += 1
                    pending = (queued['capture_us'], sent % 2 == 1, after, now)
                client.pump(.02)
                if pending is not None:
                    captured, expected, after, started = pending
                    assert time.monotonic() - started < 60, 'Probe response never committed'
                    if any(row['event'] == 'surface-commit' and row.get('source_update') and
                           row['submitted_app_us'] >= captured and row.get('response') == expected
                           for row in client.events[after:]):
                        pending = None
                        click = time.monotonic() + runner.probe_interval(sent)
            end = time.monotonic() + 1
            while time.monotonic() < end:
                client.pump(.02)
            client.finish()
            display = analyze.rows(root / 'app/display.jsonl')
            seen = visibility.inspect(display)
            intervals = client.coverage.intervals(client.run_started_us,
                max(row['app_us'] for row in display))
            values = endpoints.export(client.events, root / 'app', intervals)
            state = json.loads((root / 'app/result.json').read_text())
            recorded = analyze.recording(root / 'app', allow_partial=True)
            live = analyze.presentation(root / 'app', intervals)
            samples = sum(row['event'] == 'presentation-timing-sample' for row in client.events)
            receipts = sum(row['event'] == 'native-frame-clock' for row in client.events)
            clears = sum(row['event'] == 'presentation-timing-sample' and not row['reference_us']
                         for row in client.events)
            phased = sum(row['event'] == 'native-frame-clock' and row['phased'] for row in client.events)
            observed = sum(row['frames'] for row in client.events if row['event'] == 'pcm')
            checks = dict(population=values['raw_commit']['samples'] == probes,
                no_missing_commit=values['missing_commit'] == 0,
                no_timing_activity=(samples == receipts == 0) if not native_timing else True,
                no_recorder_gaps=state['video_gaps'] == state['audio_gaps'] == 0,
                source_pcm_preserved=observed == state['source_audio_frames'] == state['playback_source_audio_frames'],
                recorded_pcm_preserved=recorded['audio_frames'] == state['source_audio_frames'] + state['timestamp_gap_frames'])
            result.update(passed=all(checks.values()), checks=checks, commit=values['raw_commit'],
                presentation=values['valid_presentation'], endpoints=values, visibility=seen, app=state,
                live_av=live['av'], recorded_av=recorded['av'], native_receipts=receipts,
                timing_samples=samples, timing_clears=clears, phased_receipts=phased,
                wall_seconds=time.monotonic() - start,
                scope='Protected CPU engine, private virtual Weston/Pulse output; no hardware performance claim')
        finally:
            if client:
                client.close()
            if server:
                server.shutdown()
                server.server_close()
            if compositor:
                compositor.terminate()
                compositor.wait(timeout=10)
            if audio:
                audio.close()
            result['process_cleanup'] = runner.cleanup_children()
            result['scratch_cleanup'] = scratch.finish()
            result['passed'] = bool(result['passed'] and result['process_cleanup']['passed'] and result['scratch_cleanup']['passed'])
            runner.save(root / 'result.json', result)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--baseline', type=Path, required=True)
    parser.add_argument('--candidate', type=Path, required=True)
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--rounds', type=int, default=3)
    parser.add_argument('--probes', type=int, default=100)
    args = parser.parse_args()
    assert socket.gethostname() == 'alloy-gm-m4'
    work = Path('/home/builder/work/alloy')
    assert os.environ['TMPDIR'] == '/home/builder/work/tmp'
    assert args.probes >= 100 and args.rounds >= 2
    root = args.evidence.absolute()
    for path in (root, args.baseline, args.candidate):
        assert path.absolute().is_relative_to(work) and path.absolute() == path.resolve()
    assert not root.exists()
    assert ctypes.CDLL(None).prctl(36, 1, 0, 0, 0) == 0
    source = generate(work / 'support/m4/feedback-off-fixture', max(150, int(args.probes * 1.2) + 30))
    runtime = {'baseline': args.baseline.resolve(), 'candidate': args.candidate.resolve()}
    records = {'baseline': [], 'candidate': []}
    root.mkdir(parents=True)
    runner.save(root / 'inputs.json', {label: {name: digest(path / name) for name in
        ('libcef.so', 'alloy_guest_engine', 'alloy_guest_host', 'alloy_guest_media_consumer')} for label, path in runtime.items()})
    for index in range(args.rounds):
        for label in (('baseline', 'candidate') if index % 2 == 0 else ('candidate', 'baseline')):
            value = run_case(runtime[label], root / f'{index + 1}-{label}', source, args.probes)
            records[label].append(value)
            print('FEEDBACK_OFF_CASE', index + 1, label, value['passed'],
                  {key: value.get('commit', {}).get(key) for key in ('samples', 'p95_us', 'max_us')}, flush=True)
    result = compare(records['baseline'], records['candidate'])
    result['cases_passed'] = all(row['passed'] for values in records.values() for row in values)
    result['passed'] = bool(result['passed'] and result['cases_passed'])
    runner.save(root / 'result.json', result)
    print('FEEDBACK_OFF_COMPARISON', json.dumps(result), flush=True)
    return 0 if result['passed'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
