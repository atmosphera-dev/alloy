#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Live GPU process recovery and restart exhaustion on a packaged hardware run."""
import argparse
from array import array
import bisect
import functools
import http.server
import json
import os
from pathlib import Path
import subprocess
import threading
import time

from guest_test_support.media import analyze
from guest_test_support.media.client import Client
from guest_test_support.session import OwnedProcesses, descendants, process_role, process_threads
from guest_stream_probe import GPU_STREAM_CHECKS, STREAM_PASS, run_stream_probe
from ark_media_test import (capture, select_render_node, select_sink, sha256,
                            verify_audio_route, verify_bundle, wayland_session)


LIMIT_US = 40_000
SETTLE_US = 1_000_000
STEADY_SECONDS = 12


class Fixture(http.server.SimpleHTTPRequestHandler):
    def do_POST(self):
        if self.path != '/source-report':
            self.send_error(404)
            return
        self.rfile.read(int(self.headers['Content-Length']))
        self.send_response(204)
        self.end_headers()


def cpu_receipts(client, evidence, stop):
    group = Path('/sys/fs/cgroup')
    with (evidence / 'cpu.jsonl').open('x') as log:
        while not stop.is_set():
            row = dict(app_us=time.monotonic_ns() // 1000, wall_us=time.time_ns() // 1000,
                       tick_hz=os.sysconf('SC_CLK_TCK'), cores=sorted(os.sched_getaffinity(0)),
                       cgroup=dict(line.split() for line in (group / 'cpu.stat').read_text().splitlines()),
                       pressure=(group / 'cpu.pressure').read_text(), processes=[])
            app = client.process.pid
            pids = {app, *descendants(app)}
            if client.audio:
                pids.add(client.audio.process.pid)
            for pid in pids:
                proc = Path('/proc') / str(pid)
                try:
                    comm, stat = (proc / 'stat').read_text().rsplit(')', 1)
                    ticks = stat.split()
                    exe = (proc / 'exe').resolve(strict=True)
                    argv = (proc / 'cmdline').read_bytes().split(b'\0')
                    role = process_role(argv, exe, lambda: process_threads(proc)) if exe.name in (
                        'alloy_guest_host', 'alloy_guest_engine') else exe.name
                    row['processes'].append(dict(pid=pid, start=int(ticks[19]), name=comm.split('(', 1)[1],
                        ticks=int(ticks[11]) + int(ticks[12]), role=role))
                except (FileNotFoundError, ProcessLookupError, PermissionError):
                    pass
            log.write(json.dumps(row) + '\n')
            stop.wait(.25)


def source_references(app, state, pictures):
    # The capture reference describes a surface capture, not the fixture
    # picture's media PTS. Match the burned-in number to independently copied
    # source PCM cues (120 pictures / 96000 PCM frames at unity speed).
    pcm = array('f'); pcm.frombytes((app / 'audio.f32').read_bytes())
    assert len(pcm) == state['audio_frames'] * 2 and not state['timestamp_gap_frames']
    base = state['audio_base_us']
    cue_samples = analyze.pulse_samples(pcm, channels=2)
    assert len(cue_samples) >= 3 and all(abs(b - a - 96_000) < 240 for a, b in zip(cue_samples, cue_samples[1:]))
    marker = next(p for p in pictures if p['flash'] and p['number'] >= 120)
    first = min(cue_samples, key=lambda x: abs(base + x * 1_000_000 // 48_000 - marker['reference_us']))
    assert abs(base + first * 1_000_000 // 48_000 - marker['reference_us']) < 250_000
    first_number = marker['number'] // 120 * 120 - cue_samples.index(first) * 120
    for picture in pictures:
        block = (picture['number'] - first_number) // 120
        index = min(max(block, 0), len(cue_samples) - 1)
        position = cue_samples[index] + (picture['number'] - first_number - index * 120) * 800
        picture['content_reference_us'] = base + position * 1_000_000 // 48_000
        picture['outside_source_pcm'] = not 0 <= position < len(pcm) // 2


def playback_offsets(app, pictures, sheds, *, raw_capture=False):
    # Match to PCM's real device write position, not a submitted picture or
    # requested delay. Identify shed/invalid intervals instead of passing them.
    playback = [row for row in analyze.rows(app / 'playback.jsonl') if row['reference_us']]
    starts = [row['reference_us'] for row in playback]
    assert starts == sorted(set(starts)), 'non-monotonic playback references'
    samples = []
    for frame in pictures:
        ref = frame['reference_us' if raw_capture else 'content_reference_us']
        sample = dict(reference_us=ref, capture_reference_us=frame['reference_us'], app_us=frame['app_us'],
                      generation=frame['generation'], number=frame['number'], offset_us=None)
        samples.append(sample)
        if not raw_capture and frame['outside_source_pcm']:
            sample['unavailable'] = 'outside-source-pcm'
            continue
        index = bisect.bisect_right(starts, ref) - 1
        if index < 0 or ref >= playback[index]['source_end_us']:
            cut = next((row for row in sheds if row['omitted_reference_start_us'] <= ref <
                        row['omitted_reference_end_us']), None)
            sample['unavailable'] = 'live-shed' if cut else 'no-source-write'
            if cut and 'underflow_index' in cut:
                sample['underflow_index'] = cut['underflow_index']
            continue
        row = playback[index]
        timing = row.get('after')
        if not timing or not timing['playing']:
            sample['unavailable'] = 'no-running-device-position'
            continue
        sample_app = timing['app_us'] + timing['latency_us'] - (row['source_end_us'] - ref)
        sample['offset_us'] = frame['app_us'] - sample_app
    return samples


def monitored_offsets(app, pictures):
    timing = analyze.rows(app / 'monitor.jsonl')
    indices = [row['first_sample'] for row in timing]
    pcm = array('f'); pcm.frombytes((app / 'monitor.f32').read_bytes())
    beeps = []
    for index in analyze.pulse_samples(pcm, channels=2):
        row = timing[bisect.bisect_right(indices, index) - 1]
        if row['timing_valid'] and index < row['first_sample'] + row['frames']:
            beeps.append(row['first_app_us'] + (index - row['first_sample']) * 1_000_000 / 48_000)
    # A rebind frame can interrupt the same flash. The numbered fixture holds
    # a cue over more than one frame; count each source flash only once.
    samples = []
    seen = set()
    for frame in pictures:
        if not frame['flash'] or frame['outside_source_pcm']:
            continue
        cue = frame['number'] // 120
        if cue in seen:
            continue
        seen.add(cue)
        at = frame['app_us']
        index = bisect.bisect_left(beeps, at)
        nearby = beeps[max(0, index - 1):index + 1]
        beep = min(nearby, key=lambda point: abs(point - at), default=None)
        samples.append(dict(app_us=at, number=frame['number'], reference_us=frame['content_reference_us'],
                            offset_us=at - beep if beep is not None else None))
    return samples


def phase(receipts):
    offsets = [abs(row['offset_us']) for row in receipts if row['offset_us'] is not None]
    return dict(peak_us=max(offsets, default=None), measured=len(offsets),
                unavailable=sum(row['offset_us'] is None and row.get('unavailable') not in
                                ('live-shed', 'outside-source-pcm')
                                for row in receipts),
                shed_pictures=sum(row.get('unavailable') == 'live-shed' for row in receipts),
                outside_pcm=sum(row.get('unavailable') == 'outside-source-pcm' for row in receipts),
                over_limit=sum(x > LIMIT_US for x in offsets))


def kill_gpu(client, runtime):
    owned = OwnedProcesses(client.process.pid, runtime)
    try:
        at = time.monotonic_ns() // 1000
        return dict(owned.kill('gpu-process'), app_us=at)
    finally:
        owned.close()


def run(runtime, evidence, server, exhaust, gpu_device, audio):
    client = Client(runtime, evidence, arguments=('--gpu-adapter', gpu_device['node']),
                    launch_environment=dict(PULSE_SERVER=audio['audio_server'],
                                            PULSE_SINK=audio['sink']['name']))
    stop = threading.Event()
    cpu_logger = threading.Thread(target=cpu_receipts, args=(client, evidence, stop))
    cpu_logger.start()
    try:
        prepared = client.wait('prepared')
        assert prepared['gpu_pictures'] and prepared['protection'] == 'data-writes-denied', prepared
        client.wait('configured', lambda v: v['generation'] >= 2 and v['width'] == 1920)
        client.wait('audio-state', lambda v: v['state'] == 'configured')
        client.command(f'record {evidence / "app"}', 'recording', lambda v: v['ok'])
        client.send(f'navigate http://127.0.0.1:{server.server_port}/player.html')
        client.wait('load', lambda v: v['status'] == 200)
        client.command('click 960 540', 'click-queued')
        client.wait('title', lambda v: v['title'] == 'M4_MEDIA_PLAYING')
        live = lambda v: v['numbered'] and v['has_reference']
        first = client.wait('frame', lambda v: live(v) and v['gpu'])
        client.wait('pcm', lambda v: v['peak'] > .1)
        verify_audio_route(client.process.pid, audio)
        # Run the fault inside the existing measurement window, not inside
        # startup warmup. The numbered fixture is 60 fps with a flash every 120.
        before = client.wait('frame', lambda v: live(v) and v['gpu'] and v['number'] >= 510)
        client.command('retain-gpu on', 'retaining-gpu', lambda v: v['on'])
        client.run_for(.06)
        client.command('retain-gpu off', 'retaining-gpu', lambda v: not v['on'])
        # Signal only the positively identified GPU child of this test app,
        # by pidfd. Never reset or rebind the shared DRM device.
        kills = []
        previous_gpu = before
        for crash in range(3 if exhaust else 1):
            mark = len(client.events)
            kills.append(kill_gpu(client, runtime))
            (evidence / 'injected.json').write_text(json.dumps(kills) + '\n')
            if exhaust and crash < 2:
                previous_gpu = client.wait('frame', lambda v: live(v) and v['gpu'] and
                    v['generation'] > previous_gpu['generation'], after=mark, timeout=8)
                client.run_for(.55)
        cpu = client.wait('frame', lambda v: not v['gpu'], after=mark, timeout=8)
        gpu = None if exhaust else client.wait('frame', lambda v: live(v) and v['gpu'] and
            v['sequence'] > cpu['sequence'], after=mark, timeout=8)
        assert first['sequence'] < cpu['sequence'] and (gpu is None or cpu['sequence'] < gpu['sequence'])
        assert first['document'] == cpu['document'] and (gpu is None or gpu['document'] == cpu['document'])
        assert [v for v in client.events if v['event'] == 'prepared'] == [prepared]
        after = len(client.events)
        held = client.command('held-gpu', 'held-gpu-complete')
        reads = [v for v in client.events[after:] if v['event'] == 'held-gpu']
        assert len(reads) == held['references'] >= 2
        assert all(v['expected'] == v['actual'] != 0 for v in reads), reads
        for lane in ('presentation', 'recorder'):
            client.command(f'release-gpu {lane}', 'released-gpu',
                           lambda v: v['references'] == len(reads) // 2)
        for _ in range(STEADY_SECONDS + 2 if exhaust else 7):
            client.send('clock')
            client.run_for(1)
        verify_audio_route(client.process.pid, audio)
        client.finish()
        app = evidence / 'app'
        state = json.loads((app / 'result.json').read_text())
        assert not state['video_gaps'] and not state['audio_gaps'], state
        shed = state['playback_live_shed_frames']
        sheds = analyze.rows(app / 'live-audio-shed.jsonl')
        assert sheds == [{k: v for k, v in r.items() if k != 'thread'}
                         for r in client.events if r['event'] == 'live-audio-shed']
        assert sum(row['shed_frames'] for row in sheds) == shed
        for row in sheds:
            if 'underflow_app_us' in row:
                assert row['app_us'] >= row['underflow_app_us']
            assert row['queue_frames_before'] - row['queue_frames_after'] == row['shed_frames'] > 0
        assert state['playback_source_audio_frames'] + shed == state['source_audio_frames'], state
        pcm = [r for r in client.events if r['event'] == 'pcm']
        assert sum(r['frames'] for r in pcm) == state['source_audio_frames']
        assert not any(r['dropped_frames'] or r['gap_us'] for r in pcm), pcm[-5:]
        assert all(b['first_sample'] == a['first_sample'] + a['frames'] for a, b in zip(pcm, pcm[1:]))
        delivered = [r for r in client.events if r['event'] == 'frame' and r['sequence'] >= before['sequence']]
        discontinuities = [dict(previous=a['sequence'], next=b['sequence'],
                                reported=b['dropped'] - a['dropped'], generation=b['generation'],
                                same_generation=a['generation'] == b['generation'])
                           for a, b in zip(delivered, delivered[1:]) if
                           b['sequence'] != a['sequence'] + 1 or b['dropped'] != a['dropped']]
        pictures = [p for p in filter(analyze.has_picture_identity, analyze.rows(app / 'presented.jsonl'))
                    if p['numbered']]
        source_references(app, state, pictures)
        live_samples = playback_offsets(app, pictures, sheds)
        raw_capture = playback_offsets(app, pictures, sheds, raw_capture=True)
        monitor_samples = monitored_offsets(app, pictures)
        start = kills[-1]['app_us']
        cpu_pictures = [p for p in pictures if p['generation'] == cpu['generation'] and p['app_us'] >= start]
        cutoff = (cpu_pictures[0]['app_us'] if cpu_pictures else start) + SETTLE_US
        steady = [p for p in live_samples if p['app_us'] >= cutoff and p['generation'] == cpu['generation']]
        transient = [p for p in live_samples if start <= p['app_us'] < cutoff]
        post = [p for p in live_samples if gpu and p['generation'] == gpu['generation'] and p['app_us'] >= cutoff]
        # Treat unobserved transition time and unavailable native timing as
        # part of the bound, not as time known to be synchronized.
        prior_in_sync = next((p for p in reversed(live_samples) if p['app_us'] < start and
                             p['offset_us'] is not None and abs(p['offset_us']) <= LIMIT_US), None)
        after_cutoff = steady if exhaust else post
        # Find the start of the final uninterrupted measured in-limit run;
        # do not call the first good sample amid later spikes sustained.
        settled_generation = (cpu if exhaust else gpu)['generation']
        lane = [p for p in live_samples if p['generation'] == settled_generation and p['app_us'] >= start]
        sustained_in_sync = None
        for p in reversed(lane):
            if p.get('unavailable') == 'outside-source-pcm':
                continue
            if p['offset_us'] is None or abs(p['offset_us']) > LIMIT_US:
                break
            sustained_in_sync = p
        long_cpu = [p for p in delivered if p['generation'] == cpu['generation'] and live(p) and
                    p['reference_us'] >= (cpu_pictures[0]['reference_us'] + SETTLE_US if cpu_pictures else 0)]
        span = long_cpu[-1]['capture_us'] - long_cpu[0]['capture_us'] if len(long_cpu) > 1 else 0
        result = dict(first=first, cpu=cpu, recovered=gpu, held=reads, state=state, exhaust=exhaust,
                      steady=phase(steady), post=phase(post), transient=phase(transient),
                      transient_bound_us=(sustained_in_sync['app_us'] - prior_in_sync['app_us']
                                          if prior_in_sync and sustained_in_sync else None),
                      fault_to_sustained_us=(sustained_in_sync['app_us'] - start if sustained_in_sync else None),
                      switch=phase([p for p in live_samples if sustained_in_sync and
                                    start <= p['app_us'] < sustained_in_sync['app_us']]),
                      cpu_begin_app_us=cutoff, cpu_end_app_us=steady[-1]['app_us'] if steady else None,
                      cpu_fps=(len(long_cpu) - 1) * 1_000_000 / span if span else None,
                      cpu_duration_us=span, cpu_callbacks=len(long_cpu),
                      frame_discontinuities=discontinuities, catch_up_events=sheds,
                      live_samples=live_samples, raw_capture_samples=raw_capture, monitor_samples=monitor_samples)
        (evidence / 'measured.json').write_text(json.dumps(result, indent=2) + '\n')
        recording = analyze.recording(app, require_numbered_flash=True)
        result['recording'] = recording
        (evidence / 'measured.json').write_text(json.dumps(result, indent=2) + '\n')
        assert recording['audio_frames'] == state['source_audio_frames'] + state['timestamp_gap_frames'], state
        decoded_pcm = subprocess.check_output(['ffmpeg', '-v', 'error', '-nostdin', '-i',
            str(app / 'recording.mkv'), '-map', '0:a:0', '-f', 'f32le', 'pipe:1'], timeout=60)
        assert decoded_pcm == (app / 'audio.f32').read_bytes(), 'recording PCM differs from received PCM'
        assert sustained_in_sync and prior_in_sync, result['transient_bound_us']
        if exhaust:
            assert span >= (STEADY_SECONDS - 1) * 1_000_000, span
            assert all(not row['gpu'] for row in delivered if row['sequence'] >= cpu['sequence'])
            for a, b in zip(long_cpu, long_cpu[1:]):
                # Count transport gaps using all deliveries, including rebind
                # images; the numbered frame count measures visible content.
                assert a['sequence'] < b['sequence']
        accepted = result['steady' if exhaust else 'post']
        assert accepted['measured'] > 0 and accepted['over_limit'] == 0, accepted
        assert accepted['unavailable'] == 0, accepted
        assert all(d['next'] > d['previous'] and d['reported'] >= 0 for d in discontinuities), discontinuities
        assert all(d['next'] - d['previous'] - 1 <= d['reported'] for d in discontinuities
                   if d['same_generation']), discontinuities
        cues = phase([p for p in monitor_samples if cutoff <= p['app_us'] <= after_cutoff[-1]['app_us']])
        assert cues['measured'] >= (3 if exhaust else 1) and not cues['unavailable'] and not cues['over_limit'], cues
    finally:
        stop.set()
        cpu_logger.join()
        client.dispose()


def hardware_audio():
    session = wayland_session()
    address = os.environ.get('PULSE_SERVER') or f'unix:{session["xdg_runtime_dir"]}/pulse/native'
    if not address.startswith('unix:/') or not Path(address.removeprefix('unix:')).is_socket():
        raise ValueError('Hardware recovery requires the local audio-server socket')
    env = dict(os.environ, PULSE_SERVER=address)
    default = capture(['pactl', 'get-default-sink'], env=env).decode().strip()
    sinks = json.loads(capture(['pactl', '--format=json', 'list', 'sinks'], env=env))
    cards = json.loads(capture(['pactl', '--format=json', 'list', 'cards'], env=env))
    sink, output = select_sink(sinks, default, cards)
    return dict(audio_server=address, sink=sink, audio_output=output)


def observe_recovery(bundle, evidence, exhaust, gpu, audio, identity, bundle_sha256):
    evidence.mkdir()
    handler = functools.partial(Fixture, directory=bundle / 'fixtures')
    with http.server.ThreadingHTTPServer(('127.0.0.1', 0), handler) as server:
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            run(bundle / 'runtime', evidence, server, exhaust, gpu, audio)
        finally:
            server.shutdown()
            worker.join()
    marker = 'GUEST_GPU_EXHAUSTION_PASS' if exhaust else 'GUEST_GPU_RECOVERY_PASS'
    receipt = dict(schema=1, status='pass', marker=marker, exhaust=exhaust, gpu=gpu,
                   audio_output=audio['audio_output'], identity=identity, bundle_sha256=bundle_sha256,
                   measured_sha256=sha256(evidence / 'measured.json'),
                   injected_sha256=sha256(evidence / 'injected.json'))
    (evidence / 'receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print(marker, flush=True)


def observe_stream_recovery(bundle, evidence, gpu, identity, bundle_sha256):
    for check in GPU_STREAM_CHECKS:
        case = evidence / f'stream-{check}'
        run_stream_probe(bundle / 'runtime', case, check, gpu['node'])
        receipt = dict(schema=1, status='pass', marker=STREAM_PASS, gpu=gpu,
                       identity=identity, bundle_sha256=bundle_sha256,
                       result_sha256=sha256(case / 'result.json'))
        (case / 'receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
        print(f'{STREAM_PASS} {check}', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--hardware-run', action='store_true',
                        help='Explicitly opt in to killing the probe app GPU child')
    parser.add_argument('--bundle', type=Path, required=True)
    parser.add_argument('--evidence', type=Path, required=True,
                        help='Existing results directory from ./run-guest-test')
    parser.add_argument('--render-node')
    args = parser.parse_args()
    bundle = args.bundle.resolve()
    evidence = args.evidence.resolve(strict=True)
    if not args.hardware_run or os.geteuid() == 0:
        parser.error('Run unprivileged with --hardware-run on the assigned hardware')
    metadata = verify_bundle(bundle)
    identity = metadata.get('acceptance_identity')
    bundle_sha256 = sha256(bundle / 'SHA256SUMS')
    summary = json.loads((evidence / 'summary.json').read_text())
    if not identity or summary.get('acceptance_identity') != identity or \
            summary.get('bundle_sha256') != bundle_sha256 or summary.get('full_acceptance') is not True:
        parser.error('Use the passing full results of this exact acceptance bundle')
    gpu = select_render_node(args.render_node)
    if gpu['driver'].startswith('virtio') or str(gpu.get('pci_id')).upper().startswith('1AF4:'):
        parser.error('Hardware GPU recovery requires a non-virtio DRM render device')
    if gpu != summary.get('gpu'):
        parser.error('Use the same hardware render device as the full run')
    audio = hardware_audio()
    hardware = json.loads((evidence / 'hardware.json').read_text())
    if audio['audio_output']['name'] != hardware['audio_output']['name']:
        parser.error('Use the same default ALSA hardware output as the full run')
    observe_recovery(bundle, evidence / 'gpu-recovery', False, gpu, audio, identity, bundle_sha256)
    observe_recovery(bundle, evidence / 'gpu-exhaustion', True, gpu, audio, identity, bundle_sha256)
    observe_stream_recovery(bundle, evidence, gpu, identity, bundle_sha256)


if __name__ == '__main__':
    main()
