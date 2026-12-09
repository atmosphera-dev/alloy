#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Actual Player survives suppressed/resumed presentation and timing holes."""
import argparse
import ctypes
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import time

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
import ark_media_test as runner
from guest_test_support.cleanup import finalize_receipt, stop_process
from guest_test_support.media.devices import AudioService
from guest_test_support.media.coverage import PresentationCoverage
from guest_test_support.media import suppression, visibility


def assert_live_writes(rows, hidden, shown):
    """Require a continuous run of real device submissions spanning both markers."""
    writes = [row for row in rows if not row['silence']]
    assert hidden < shown
    before = [row for row in writes if row['write_done_us'] < hidden]
    during = [row for row in writes if hidden <= row['write_started_us'] and row['write_done_us'] < shown]
    after = [row for row in writes if shown <= row['write_started_us']]
    assert before and during and after, 'Missing source writes before, during or after hide'
    first, last = before[-1], after[0]
    run = writes[writes.index(first):writes.index(last)+1]
    for previous, current in zip(run, run[1:]):
        assert (current['sequence'] == previous['sequence'] + 1 and
                current['reference_us'] == previous['source_end_us'] and
                not current['device_started']), ('Interrupted live device writes across hide/show', previous, current)
    return dict(before_sequence=first['sequence'], hidden_writes=len(during), after_sequence=last['sequence'])


def finish_run(root, outcomes):
    result = dict(passed=all(row['passed'] for row in outcomes.values()), cases=outcomes)
    runner.save(root / 'result.json', result)
    if result['passed']:
        print('REFERENCE_HIDDEN_RECOVERY_PASS', flush=True)
    return 0 if result['passed'] else 1


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--evidence',type=Path,required=True)
    args=parser.parse_args()
    assert socket.gethostname()=='alloy-gm-m4'
    assert os.environ['TMPDIR']=='/home/builder/work/tmp'
    work=Path('/home/builder/work/alloy');root=args.evidence.absolute()
    assert root.is_relative_to(work) and root==root.resolve()
    root.mkdir(parents=True,exist_ok=False)
    assert ctypes.CDLL(None).prctl(36,1,0,0,0)==0
    commands=json.loads((work/'evidence/clock-owner/green-build.json').read_text())['commands']
    command=next(c for c in commands if c[0]=='g++')
    original=str(work/'repo/tools/testdata/reference-clock-startup.cc')
    command[command.index(original)]=str(work/'repo/tools/testdata/reference-hidden.cc')
    binary=work/'runtime/reference_hidden_test';command[-1]=str(binary)
    subprocess.run(command,check=True,timeout=120)
    injector=work/'runtime/reference-timing-hole.so'
    subprocess.run(['gcc','-std=c11','-shared','-fPIC','-O2','-Wall','-Wextra','-Werror',
        str(work/'repo/tools/testdata/reference-timing-hole.c'),'-ldl','-lpulse','-o',str(injector)],check=True,timeout=30)
    outcomes={}
    for name in ('hidden-resumed','timing-hole','output-lost'):
        case=root/name;case.mkdir();private=case/'private';private.mkdir()
        env=runner.environment(private,binary.parent,dict(audio_server='unix:/unused',sink=dict(name='alloy_app')))
        runtime=case/'run';runtime.mkdir(mode=0o700)
        env.update(XDG_RUNTIME_DIR=str(runtime),WAYLAND_DISPLAY='w')
        # Headless finish-frame is a 16 ms timer. The default 7 ms repaint
        # window adds another ~10 ms and cannot meet its advertised 60 Hz.
        # Schedule within that real period; never alter feedback or thresholds.
        config=case/'weston.ini'
        config.write_text('[core]\nrepaint-window=16\n')
        compositor=audio=fixture=None
        outcome=dict(passed=False)
        with (case/'compositor.log').open('wb') as log,(case/'fixture.log').open('wb') as output:
            try:
                audio=AudioService(case/'audio',env);env['PULSE_SERVER']=audio.server
                compositor=subprocess.Popen(['weston','--backend=headless','--renderer=pixman','--width=1280','--height=720',
                    '--idle-time=0','--config='+str(config),'--socket=w','--shell=kiosk'],env=env,stdout=log,stderr=subprocess.STDOUT)
                deadline=time.monotonic()+20
                while not (runtime/'w').exists():
                    assert compositor.poll() is None and time.monotonic()<deadline
                    time.sleep(.02)
                if name=='timing-hole':env['LD_PRELOAD']=str(injector)
                fixture=subprocess.Popen([str(binary),str(case/'app')],env=env,stdout=output,stderr=subprocess.STDOUT)
                deadline=time.monotonic()+20
                while not (case/'app/monitor-route.json').exists():
                    assert fixture.poll() is None and time.monotonic()<deadline
                    time.sleep(.02)
                time.sleep(3)
                if name=='hidden-resumed':
                    hidden_start=suppression.hide(compositor)
                    before={leaf:(case/'app'/leaf).stat().st_size for leaf in ('audio.f32','recorded.jsonl')}
                    time.sleep(3)
                    after={leaf:(case/'app'/leaf).stat().st_size for leaf in before}
                    assert all(after[leaf]>before[leaf] for leaf in before),(before,after)
                    hidden_end=suppression.show(compositor)
                    outcome['hidden_window_app_us']=[hidden_start,hidden_end]
                    outcome['recorder_advanced_while_hidden']=dict(before=before,after=after)
                elif name=='output-lost':
                    audio.close();audio=None
                assert fixture.wait(timeout=30)==0,(case/'fixture.log').read_text()
                state=json.loads((case/'app/result.json').read_text())
                assert state['encoded'] and state['muxed'] and not state['failed'],state
                assert state['audio_frames']==state['source_audio_frames']==1200*480,state
                assert state['video_frames']==240 and state['video_gaps']==state['audio_gaps']==state['timestamp_gap_frames']==0,state
                if name=='hidden-resumed':
                    writes=[json.loads(line) for line in (case/'app/playback.jsonl').read_text().splitlines()]
                    outcome['live_writes']=assert_live_writes(writes,hidden_start,hidden_end)
                if name!='output-lost':assert state['playback_source_audio_frames']==1200*480,state
                display=[json.loads(line) for line in (case/'app/display.jsonl').read_text().splitlines()]
                shown=[json.loads(line) for line in (case/'app/presented.jsonl').read_text().splitlines()]
                assert shown and all(row['app_us']>=row['reference_app_us']+row['mapping_uncertainty_us'] for row in shown)
                coverage=PresentationCoverage()
                for row in display:coverage.observe(row)
                first=next(row['app_us'] for row in display if row['event']=='surface-commit')
                end=display[-1]['app_us']
                if name=='hidden-resumed':
                    outcome['suppression']=suppression.assert_classified(display,hidden_start,hidden_end)
                observations=[json.loads(line) for line in (case/'app/audio-observations.jsonl').read_text().splitlines()]
                if name=='timing-hole':
                    assert 'TIMING_HOLE_INJECTED state=2' in (case/'fixture.log').read_text()
                    assert any(row['status']=='timing-unavailable' for row in observations),observations
                    assert {row['channel'] for row in observations if row['status']=='timing-unavailable'}=={'playback','monitor'}
                    assert observations[-1]['status']=='ready',observations
                    monitor=[json.loads(line) for line in (case/'app/monitor.jsonl').read_text().splitlines()]
                    unavailable=[row for row in monitor if not row['timing_valid']]
                    assert unavailable and all(row['first_app_us'] is None and row.get('latency_us') is None for row in unavailable)
                    assert 'MONITOR_HOLE_INJECTED' in (case/'fixture.log').read_text()
                    assert sum(row.get('missing_frames',0) for row in monitor)>0
                    assert sum(row['frames'] for row in monitor)*8==(case/'app/monitor.f32').stat().st_size
                if name=='output-lost':
                    assert state['output_lost'] and 'FIXTURE_EVENT output-unavailable' in (case/'fixture.log').read_text()
                decoded=json.loads(subprocess.check_output(['ffprobe','-v','error','-count_frames','-select_streams','v:0',
                    '-show_entries','stream=nb_read_frames','-of','json',str(case/'app/recording.mkv')],timeout=60))
                assert int(decoded['streams'][0]['nb_read_frames'])==240
                pixels=subprocess.check_output(['ffmpeg','-v','error','-nostdin','-i',str(case/'app/recording.mkv'),
                    '-map','0:v:0','-vf','crop=256:16:0:0,scale=32:2:flags=neighbor,format=gray',
                    '-fps_mode','passthrough','-f','rawvideo','pipe:1'],timeout=60)
                assert len(pixels)==240*64
                numbers=[sum(int(pixels[index*64+bit]>127)<<bit for bit in range(32)) for index in range(240)]
                assert numbers==[0xa5000000|index for index in range(240)],numbers
                pcm=subprocess.check_output(['ffmpeg','-v','error','-nostdin','-i',str(case/'app/recording.mkv'),
                    '-map','0:a:0','-f','f32le','pipe:1'],timeout=60)
                assert pcm==struct.pack('<f',.25)*(1200*480*2),'Muxed source PCM changed or truncated'
                outcome.update(passed=True,app=state,visibility=visibility.inspect(display),valid_seconds=coverage.seconds(first,end,False),
                    audio_observations=observations,decoded_recording_frames=240,decoded_recording_ids_preserved=True,
                    decoded_source_pcm_preserved=True,
                    scope='Synthetic CPU source, actual Player/Pulse/Wayland/encoder; not engine or hardware acceptance')
            finally:
                finalize_receipt(case / 'result.json', outcome,
                    compositor=lambda: stop_process(compositor, resume=True, timeout=10),
                    fixture=lambda: stop_process(fixture, timeout=10),
                    audio=lambda: audio.close() if audio else None,
                    cleanup=runner.cleanup_children)
            outcomes[name]=outcome
            print('REFERENCE_HIDDEN_CASE',name,outcome['passed'],flush=True)
    return finish_run(root, outcomes)


if __name__=='__main__':raise SystemExit(main())
