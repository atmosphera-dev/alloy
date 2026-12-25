#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Build/run the real Player's recorder sample-grid regression on a build guest."""
import argparse
import ctypes
import json
import os
from pathlib import Path
import struct
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import ark_media_test as runner
from guest_test_support.cleanup import finalize_receipt
from guest_test_support.media.devices import AudioService
from workspace import temp_path, validate_output, workspace_path

TARGET = 'alloy_reference_audio_quantization'
CASES = ('exact', 'quantized-early', 'quantized-late', 'gap', 'overlap')


def build_command(repo, runtime):
    """Build the standalone fixture with the normal Player's native GN deps."""
    configurations = {'Verify_Alloy': 'verify', 'Release_Alloy': 'release'}
    if runtime.parent != repo.parent / 'src/out' or runtime.name not in configurations:
        raise ValueError('Expected the selected workspace Verify or Release output')
    return [sys.executable, str(repo / 'tools/alloy_build.py'), '--config',
            configurations[runtime.name], '--target', TARGET, '--timeout', '32400']


def expected_pcm(mode):
    """Independent interleaved oracle for the fixture's public planar packets."""
    if mode not in CASES:
        raise ValueError('Unknown quantization case')
    packets = [b''.join(struct.pack('<ff', sequence / 8 + frame / 65536,
                                    -sequence / 8 - frame / 65536)
                        for frame in range(480)) for sequence in range(1, 4)]
    if mode == 'overlap':
        return packets[0]
    return packets[0] + (bytes(8) if mode == 'gap' else b'') + packets[1] + packets[2]


def check_player(mode, state, events, source, playback):
    """Check outcomes, including explicit rejection rather than skipped PCM."""
    expected = expected_pcm(mode)
    finishes = [row['finished'] for row in events if row['event'] == 'fixture-finish']
    errors = [row.get('reason') for row in events if row['event'] == 'player-error']
    gaps = [row['frames'] for row in events if row['event'] == 'recorder-timestamp-gap']
    assert source == expected, 'Recorded source PCM changed, was skipped, or has wrong silence'
    assert state['audio_gaps'] == state['video_gaps'] == 0, state
    assert not state['output_lost'], state
    if mode == 'overlap':
        assert finishes == [False] and state['failed'], (finishes, state)
        assert errors == ['recorder-overlapping-audio-reference'], errors
        assert not gaps and state['timestamp_gap_frames'] == 0, (gaps, state)
        assert state['source_audio_frames'] == state['audio_frames'] == 480, state
        return
    gap_frames = int(mode == 'gap')
    assert finishes == [True] and not errors and not state['failed'], (finishes, errors, state)
    assert state['encoded'] and state['muxed'] and state['video_frames'] == 3, state
    assert state['source_audio_frames'] == state['playback_source_audio_frames'] == 1440, state
    assert state['audio_frames'] == 1440 + gap_frames, state
    assert state['timestamp_gap_frames'] == gap_frames, state
    assert gaps == ([1] if gap_frames else []), gaps
    assert state['playback_live_shed_frames'] == 0, state
    assert [row['sequence'] for row in playback if not row['silence']] == [1, 2, 3], playback


def check_mux(app, mode):
    """Observe the final muxed consumer output, not just the recorder buffer."""
    recording = str(app / 'recording.mkv')
    pcm = subprocess.check_output(['ffmpeg', '-v', 'error', '-nostdin', '-i', recording,
        '-map', '0:a:0', '-c:a', 'pcm_f32le', '-f', 'f32le', 'pipe:1'], timeout=60)
    assert pcm == expected_pcm(mode), 'Muxed audio changed or lost source frames/silence'
    video = json.loads(subprocess.check_output(['ffprobe', '-v', 'error', '-count_frames',
        '-select_streams', 'v:0', '-show_entries', 'stream=nb_read_frames', '-of', 'json',
        recording], timeout=60))
    assert int(video['streams'][0]['nb_read_frames']) == 3, video
    return dict(decoded_audio_frames=len(pcm) // 8, decoded_video_frames=3,
                source_pcm_byte_exact=True)


def run_case(binary, runtime, case, mode):
    case.mkdir()
    private = case / 'private'
    private.mkdir()
    env = runner.environment(private, runtime,
        dict(audio_server='unix:/unused', sink=dict(name='alloy_app')))
    audio = None
    result = dict(passed=False)
    try:
        audio = AudioService(case / 'audio', env)
        env['PULSE_SERVER'] = audio.server
        with (case / 'run.log').open('wb') as log:
            process = subprocess.run([str(binary), str(case / 'app'), mode], env=env,
                stdout=log, stderr=subprocess.STDOUT, timeout=60, start_new_session=True)
        result['returncode'] = process.returncode
        assert process.returncode == 0, 'See run.log for fixture failure'
        app = case / 'app'
        state = json.loads((app / 'result.json').read_text())
        events = [json.loads(line) for line in (case / 'run.log').read_text().splitlines()
                  if line.startswith('{')]
        playback = [json.loads(line) for line in (app / 'playback.jsonl').read_text().splitlines()]
        check_player(mode, state, events, (app / 'audio.f32').read_bytes(), playback)
        result.update(app=state, events=events)
        if mode != 'overlap':
            result['mux'] = check_mux(app, mode)
        result['passed'] = True
    except Exception as error:
        result['error'] = str(error)
    finally:
        finalize_receipt(case / 'result.json', result,
            audio=lambda: audio.close() if audio else None, cleanup=runner.cleanup_children)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--runtime', type=Path, required=True)
    parser.add_argument('--evidence', type=Path, required=True)
    args = parser.parse_args()
    repo = Path(__file__).resolve().parents[2]
    work = workspace_path(repo)
    runtime, root = args.runtime.absolute(), args.evidence.absolute()
    validate_output(work, runtime, repo)
    if runtime != runtime.resolve() or root != root.resolve() or not root.is_relative_to(work / 'evidence'):
        parser.error('Runtime and evidence must stay in the non-symlink guest workspace')
    if os.environ.get('TMPDIR') != str(temp_path(work)):
        parser.error('Set TMPDIR to the workspace disk-backed temp directory')
    command = build_command(repo, runtime)
    root.mkdir(parents=True, exist_ok=False)
    if ctypes.CDLL(None).prctl(36, 1, 0, 0, 0) != 0:
        raise RuntimeError('Cannot establish fixture child cleanup ownership')
    result = dict(passed=False, build_command=command, cases={},
                  scope='Synthetic public CPU/PCM leases, actual Player/Pulse/encoder; no engine or hardware acceptance')
    try:
        with (root / 'build.log').open('wb') as log:
            subprocess.run(command, cwd=work, check=True, stdout=log,
                           stderr=subprocess.STDOUT, timeout=34200)
        for mode in CASES:
            result['cases'][mode] = run_case(runtime / TARGET, runtime, root / mode, mode)
        result['passed'] = all(case['passed'] for case in result['cases'].values())
    except Exception as error:
        result['error'] = str(error)
    finally:
        finalize_receipt(root / 'result.json', result, cleanup=runner.cleanup_children)
    print('REFERENCE_AUDIO_QUANTIZATION', 'PASS' if result['passed'] else 'FAIL', flush=True)
    return 0 if result['passed'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
