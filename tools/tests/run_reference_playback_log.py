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

def check_restart(state, source, timing, cuts, log):
    stall = next(row for row in timing if row['sequence'] == 12)
    resume = [row for row in timing if 12 < row['sequence'] <= 16]
    sheds = state['playback_live_shed_frames']
    indexes = [int(line.split()[-1]) for line in log.splitlines() if line.startswith('PLAYBACK_NATIVE_UNDERRUN ')]
    expected = array('f', (0.125 + sequence / 512 for sequence in range(1, 65) for _ in range(960)))
    matched_cut = any(
        cut['underflow_index'] in indexes and cut['queue_frames_before'] == 480 and
        cut['shed_frames'] > 0 and any(
            row['reference_us'] == cut['first_retained_reference_us'] and
            cut['omitted_reference_start_us'] < row['reference_us'] <= row['write_started_us']
            for row in resume)
        for cut in cuts)
    return dict(
        native_underrun=len(indexes) == 1 and indexes[0] > 0,
        restarted=any(row['device_started'] for row in [stall, *resume]),
        single_arrivals=len(resume) == 4 and all(row['queued_packets'] == 0 for row in resume),
        live_reanchored=matched_cut and sum(cut['underflow_index'] in indexes for cut in cuts) == 1 and
            state['playback_source_audio_frames'] + sheds == 64*480,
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

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary',type=Path,required=True)
    parser.add_argument('--injector',type=Path,required=True)
    parser.add_argument('--evidence',type=Path,required=True)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument('--restart',action='store_true')
    modes.add_argument('--jitter',action='store_true')
    args=parser.parse_args()
    assert socket.gethostname()=='alloy-gm-m4'
    assert os.environ['TMPDIR']=='/home/builder/work/tmp'
    work=Path('/home/builder/work/alloy')
    binary,injector,root=args.binary.resolve(),args.injector.resolve(),args.evidence.absolute()
    assert all(path.is_relative_to(work) for path in (binary,injector,root))
    assert root==root.resolve()
    root.mkdir(parents=True,exist_ok=False)
    assert ctypes.CDLL(None).prctl(36,1,0,0,0)==0
    private=root/'private';private.mkdir()
    env=runner.environment(private,binary.parent,dict(audio_server='unix:/unused',sink=dict(name='alloy_app')))
    audio=None;result=dict(passed=False)
    try:
        audio=AudioService(root/'audio',env)
        env.update(PULSE_SERVER=audio.server,LD_PRELOAD=str(injector))
        if args.jitter: env['ALLOY_TEST_JITTER']='1'
        with (root/'run.log').open('wb') as log:
            command=[str(binary),str(root/'app')]
            if args.restart:command.append('--restart')
            if args.jitter:command.append('--jitter')
            process=subprocess.run(command,env=env,stdout=log,stderr=subprocess.STDOUT,timeout=20)
        state=json.loads((root/'app/result.json').read_text())
        samples=array('f');samples.frombytes((root/'app/monitor.f32').read_bytes())
        active=[i for i in range(len(samples)//2) if abs(samples[i*2])>.12]
        assert active,'No monitored source PCM'
        holes=sum(abs(samples[i*2])<=.12 for i in range(active[0],active[-1]+1))
        injected='PLAYBACK_EVIDENCE_STALL_150MS' in (root/'run.log').read_text()
        result.update(returncode=process.returncode,injected=injected,app=state,
            interior_silent_frames=holes,observed_active_frames=len(active))
        source=array('f');source.frombytes((root/'app/audio.f32').read_bytes())
        timing=[json.loads(line) for line in (root/'app/playback.jsonl').read_text().splitlines()]
        complete_timing=[row['sequence'] for row in timing]==list(range(1,33)) and all(
            all(key in row for key in ('before','after','arrival_us','dequeued_us','write_started_us','write_done_us'))
            for row in timing)
        result['timing_rows_preserved']=complete_timing
        result['passed']=process.returncode==0 and injected and holes==0 and len(active)==32*480 and \
            len(source)==32*480*2 and all(value==.25 for value in source) and \
            complete_timing and \
            state['source_audio_frames']==state['playback_source_audio_frames']==state['audio_frames']==32*480 and \
            state['audio_gaps']==state['timestamp_gap_frames']==0
        if args.restart:
            cuts = [json.loads(line) for line in (root/'app/live-audio-shed.jsonl').read_text().splitlines()]
            result['restart']=check_restart(state, source, timing, cuts, (root/'run.log').read_text())
            result['passed']=process.returncode==0 and all(result['restart'].values())
        if args.jitter:
            cuts = [json.loads(line) for line in (root/'app/live-audio-shed.jsonl').read_text().splitlines()]
            result['jitter']=check_jitter(state, source, timing, cuts, (root/'run.log').read_text())
            result['passed']=process.returncode==0 and all(result['jitter'].values())
    finally:
        if audio:audio.close()
        result['cleanup']=runner.cleanup_children()
        result['passed']=bool(result['passed'] and result['cleanup']['passed'])
        runner.save(root/'result.json',result)
    print('PLAYBACK_LOG_REGRESSION',json.dumps(result),flush=True)
    return 0 if result['passed'] else 1
if __name__=='__main__':raise SystemExit(main())
