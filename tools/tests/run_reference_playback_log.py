#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Run actual Player with a deliberately blocked evidence sink on gm-m4."""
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

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary',type=Path,required=True)
    parser.add_argument('--injector',type=Path,required=True)
    parser.add_argument('--evidence',type=Path,required=True)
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
        with (root/'run.log').open('wb') as log:
            process=subprocess.run([str(binary),str(root/'app')],env=env,stdout=log,stderr=subprocess.STDOUT,timeout=20)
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
        result['passed']=process.returncode==0 and injected and holes==0 and len(source)==32*480*2 and all(value==.25 for value in source) and \
            complete_timing and \
            state['source_audio_frames']==state['playback_source_audio_frames']==state['audio_frames']==32*480 and \
            state['audio_gaps']==state['timestamp_gap_frames']==0
    finally:
        if audio:audio.close()
        result['cleanup']=runner.cleanup_children()
        result['passed']=bool(result['passed'] and result['cleanup']['passed'])
        runner.save(root/'result.json',result)
    print('PLAYBACK_LOG_REGRESSION',json.dumps(result),flush=True)
    return 0 if result['passed'] else 1
if __name__=='__main__':raise SystemExit(main())
