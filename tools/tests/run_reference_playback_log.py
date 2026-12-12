#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Run Player against an injected evidence or native write stall on gm-m4."""
from array import array
import argparse
import ctypes
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
import ark_media_test as runner
from guest_test_support.media.devices import AudioService

def check_logging_monitor(samples, active, monitor, submitted_frames, fragment_bytes):
    result = dict(passed=False, submitted_frames=submitted_frames,
                  fragment_frames=fragment_bytes // 8)
    if not active or fragment_bytes % 8 or not 0 < result['fragment_frames'] < submitted_frames:
        return result
    # pa_stream_get_buffer_attr reports the negotiated monitor fragment size.
    # Allow at most one such fragment at each edge, never inside the stream.
    # The injector numbers the actual post-resampler frames on the right.
    first = (samples[2 * active[0] + 1] - .25) * 65536
    if not 0 <= first < submitted_frames or not first.is_integer():
        return result
    first = int(first)
    tail = submitted_frames - first - len(active)
    result.update(omitted_start_frames=first, omitted_end_frames=tail)
    position = 0
    for row in monitor:
        if row.get('missing_frames') or row['first_sample'] != position:
            return result
        position += row['frames']
    result['passed'] = (first <= result['fragment_frames'] and
                        0 <= tail <= result['fragment_frames'] and
                        position * 2 == len(samples) and
                        all(index == active[0] + i and samples[2 * index] == .25 and
                            samples[2 * index + 1] == .25 + (first + i) / 65536
                            for i, index in enumerate(active)))
    return result


def check_restart(state, source, timing, cuts, log):
    stall = next(row for row in timing if row['sequence'] == 12)
    resume = [row for row in timing if 12 < row['sequence'] <= 16]
    indexes = [int(line.split()[-1]) for line in log.splitlines() if line.startswith('PLAYBACK_NATIVE_UNDERRUN ')]
    expected = array('f', (0.125 + sequence / 512 for sequence in range(1, 65) for _ in range(960)))
    return dict(
        native_underrun=len(indexes) == 1 and indexes[0] > 0,
        restarted=any(row['device_started'] for row in [stall, *resume]),
        single_arrivals=len(resume) == 4 and all(row['queued_packets'] == 0 for row in resume),
        no_shed=not cuts and state['playback_live_shed_frames'] == 0 and
            state['playback_source_audio_frames'] == 64*480,
        complete_writes=[row['sequence'] for row in resume] == list(range(13, 17)) and
            all(row['reference_us'] == previous['source_end_us'] and 'after' in row
                for previous, row in zip([stall, *resume], resume)),
        recording_lossless=state['source_audio_frames'] == state['audio_frames'] == 64*480 and
            state['audio_gaps'] == state['timestamp_gap_frames'] == 0 and
            source == expected)

def check_jitter(state, source, timing, cuts, log):
    replay = [int(line.split()[-1]) for line in log.splitlines() if line.startswith('PLAYBACK_JITTER_REPLAY ')]
    seed = [int(line.split()[-1]) for line in log.splitlines() if line.startswith('PLAYBACK_JITTER_SEED ')]
    control = [row for row in timing if 12 <= row['sequence'] <= 60]
    expected = array('f', (0.125 + sequence / 512 for sequence in range(1, 65) for _ in range(960)))
    return dict(
        stale_report=len(replay) == 1 and replay == seed and bool(control) and
            control[0].get('before', {}).get('read_index', -1) > replay[0],
        uninterrupted='PLAYBACK_JITTER_NATIVE_UNDERRUN ' not in log,
        no_restart=len(control) == 49 and not any(row['device_started'] for row in control),
        no_shed=not cuts and state['playback_source_audio_frames'] == 64*480,
        recording_lossless=source == expected and state['audio_gaps'] == state['timestamp_gap_frames'] == 0)

def check_later_cues(timing, pictures, samples, monitor):
    reveals = {row['reference_us']: row['app_us'] for row in pictures}
    pairs = []
    for row in timing:
        if row['sequence'] not in (245, 255, 265):
            continue
        marker = .125 + row['sequence'] / 512
        for chunk in monitor:
            if not chunk['timing_valid']:
                continue
            start = chunk['first_sample']
            match = next((i for i in range(start, start + chunk['frames'])
                          if samples[2*i] == marker), None)
            if match is not None:
                played = chunk['first_app_us'] + (match - start) * 1_000_000 // 48_000
                pairs.append((reveals[row['reference_us']], played))
                break
    # Each numbered pair belongs to its own observation turn: both sides of a
    # cue occur before either side of the next cue. Actual ms gates are CT-only.
    return len(pairs) == 3 and all(max(a) < min(b) for a, b in zip(pairs, pairs[1:]))


def check_long_stall(state, source, timing, cuts, log, pictures, samples, monitor):
    stalled = next(row for row in timing if row['sequence'] == 125)
    cut = cuts[0] if len(cuts) == 1 else {}
    retained = next((row for row in timing if row['reference_us'] == cut.get('first_retained_reference_us')), None)
    later = [row for row in timing if 245 <= row['sequence'] <= 265]
    expected = array('f', (0.125 + sequence / 512 for sequence in range(1, 271) for _ in range(960)))
    return dict(
        injected='PLAYBACK_600MS_STALL_OVER' in log and any(
            row['queued_packets'] >= 55 for row in timing if 125 < row['sequence'] < 133),
        one_shed_to_target=bool(retained and stalled['write_done_us'] <= cut['app_us'] <= retained['write_started_us']
            and cut['queue_frames_before'] - cut['shed_frames'] == cut['queue_frames_after']
            and cut['setpoint_us_before'] == cut['setpoint_us_after'] == stalled['setpoint_us']
            and abs(cut['projected_latency_us_after'] - cut['setpoint_us_after']) <= 2_000),
        largest_safe_cut=bool(cut and cut['requested_shed_frames'] > cut['queue_frames_before']
            and cut['shed_frames'] == cut['queue_frames_before'] - 1 and cut['queue_frames_after'] == 1),
        later_at_target=len(later) == 21 and all(row['queued_packets'] <= 2 and
            row['setpoint_us'] == stalled['setpoint_us'] for row in later),
        later_cues_aligned=check_later_cues(timing, pictures, samples, monitor),
        recording_lossless=source == expected and state['audio_gaps'] == state['timestamp_gap_frames'] == 0 and
            state['playback_source_audio_frames'] + state['playback_live_shed_frames'] == 270*480)


def check_throttle(timing, pictures, cuts):
    picture, = pictures
    playing = [row for row in timing if 12 <= row['sequence'] <= 90]
    completed = [row['after'] for row in playing if 'after' in row]
    return dict(
        presenter_throttled=playing[0]['write_done_us'] < picture['app_us'] < playing[-1]['write_started_us'],
        device_paced=[row['sequence'] for row in playing] == list(range(12, 91)) and all(
            row['queued_packets'] <= 2 and 'after' in row for row in playing) and all(
            a['write_index'] < b['write_index'] and a['position_us'] <= b['position_us']
            for a, b in zip(completed, completed[1:])),
        no_sheds=not cuts)

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary',type=Path,required=True)
    parser.add_argument('--injector',type=Path)
    parser.add_argument('--evidence',type=Path,required=True)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument('--restart',action='store_true')
    modes.add_argument('--jitter',action='store_true')
    modes.add_argument('--long-stall',action='store_true')
    modes.add_argument('--throttle',action='store_true')
    args=parser.parse_args()
    if not args.throttle and args.injector is None:
        parser.error('--injector is required for stall and jitter cases')
    assert socket.gethostname()=='alloy-gm-m4'
    assert os.environ['TMPDIR']=='/home/builder/work/tmp'
    work=Path('/home/builder/work/alloy')
    binary,root=args.binary.resolve(),args.evidence.absolute()
    assert all(path.is_relative_to(work) for path in (binary,root))
    assert root==root.resolve()
    root.mkdir(parents=True,exist_ok=False)
    assert ctypes.CDLL(None).prctl(36,1,0,0,0)==0
    private=root/'private';private.mkdir()
    env=runner.environment(private,binary.parent,dict(audio_server='unix:/unused',sink=dict(name='alloy_app')))
    audio=None;result=dict(passed=False)
    try:
        audio=AudioService(root/'audio',env)
        env['PULSE_SERVER'] = audio.server
        if args.injector:
            injector = args.injector.resolve()
            assert injector.is_relative_to(work)
            env['LD_PRELOAD'] = str(injector)
        if args.jitter: env['ALLOY_TEST_JITTER']='1'
        if args.long_stall: env['ALLOY_TEST_LONG_STALL']='1'
        with (root/'run.log').open('wb') as log:
            command=[str(binary),str(root/'app')]
            if args.restart:command.append('--restart')
            if args.jitter:command.append('--jitter')
            if args.long_stall:command.append('--long-stall')
            if args.throttle:command.append('--throttle')
            process=subprocess.run(command,env=env,stdout=log,stderr=subprocess.STDOUT,timeout=20)
        state=json.loads((root/'app/result.json').read_text())
        samples=array('f');samples.frombytes((root/'app/monitor.f32').read_bytes())
        active=[i for i in range(len(samples)//2) if abs(samples[i*2])>.12]
        assert active,'No monitored source PCM'
        holes=sum(abs(samples[i*2])<=.12 for i in range(active[0],active[-1]+1))
        log = (root/'run.log').read_text()
        injected='PLAYBACK_EVIDENCE_STALL_150MS' in log
        result.update(returncode=process.returncode,injected=injected,app=state,
            interior_silent_frames=holes,observed_active_frames=len(active))
        source=array('f');source.frombytes((root/'app/audio.f32').read_bytes())
        timing=[json.loads(line) for line in (root/'app/playback.jsonl').read_text().splitlines()]
        complete_timing=[row['sequence'] for row in timing]==list(range(1,33)) and all(
            all(key in row for key in ('before','after','arrival_us','dequeued_us','write_started_us','write_done_us'))
            for row in timing)
        result['timing_rows_preserved']=complete_timing
        if not (args.restart or args.jitter or args.long_stall or args.throttle):
            sizes = [tuple(map(int, line.split()[1:])) for line in log.splitlines()
                     if line.startswith('PLAYBACK_NATIVE_PCM ')]
            monitor = [json.loads(line) for line in (root/'app/monitor.jsonl').read_text().splitlines()]
            device = check_logging_monitor(samples, active, monitor, *sizes[0]) if len(sizes) == 1 else {'passed': False}
            if device['passed'] and complete_timing:
                device['write_indices_match'] = (device['submitted_frames'] * 8 ==
                    timing[-1]['after']['write_index'] - timing[0]['before']['write_index'])
            result['device_pcm'] = device
            result['passed']=process.returncode==0 and injected and holes==0 and device['passed'] and \
                device.get('write_indices_match', False) and \
                len(source)==32*480*2 and all(value==.25 for value in source) and \
                complete_timing and \
                state['source_audio_frames']==state['playback_source_audio_frames']==state['audio_frames']==32*480 and \
                state['audio_gaps']==state['timestamp_gap_frames']==0
        if args.restart:
            cuts = [json.loads(line) for line in (root/'app/live-audio-shed.jsonl').read_text().splitlines()]
            result['restart']=check_restart(state, source, timing, cuts, log)
            result['passed']=process.returncode==0 and all(result['restart'].values())
        if args.jitter:
            cuts = [json.loads(line) for line in (root/'app/live-audio-shed.jsonl').read_text().splitlines()]
            result['jitter']=check_jitter(state, source, timing, cuts, log)
            result['passed']=process.returncode==0 and all(result['jitter'].values())
        if args.long_stall or args.throttle:
            cuts = [json.loads(line) for line in (root/'app/live-audio-shed.jsonl').read_text().splitlines()]
            pictures = [json.loads(line) for line in (root/'app/presented.jsonl').read_text().splitlines()]
            if args.long_stall:
                monitor = [json.loads(line) for line in (root/'app/monitor.jsonl').read_text().splitlines()]
                check = check_long_stall(state, source, timing, cuts, log,
                                         pictures, samples, monitor)
            else:
                check = check_throttle(timing, pictures, cuts)
            result['live_queue'] = check
            result['passed'] = process.returncode == 0 and all(check.values())
    finally:
        if audio:audio.close()
        result['cleanup']=runner.cleanup_children()
        result['passed']=bool(result['passed'] and result['cleanup']['passed'])
        runner.save(root/'result.json',result)
    print('PLAYBACK_LOG_REGRESSION',json.dumps(result),flush=True)
    return 0 if result['passed'] else 1
if __name__=='__main__':raise SystemExit(main())
