#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Cloud-only protected CPU source -> native window + independent recorder proof.

This never stands in for ark's protected GPU/real-audio/display acceptance.
"""
import argparse
import ctypes
import http.server
import json
import os
from pathlib import Path
import socket
import subprocess
import signal
import sys
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import ark_media_test as runner
from guest_media_probe import Handler
from guest_test_support.media import analyze, visibility
from guest_test_support.media.devices import AudioService


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--runtime', type=Path)
    parser.add_argument('--source', type=Path)
    parser.add_argument('--hidden', action='store_true')
    args = parser.parse_args()
    assert socket.gethostname() == 'alloy-gm-m4'
    assert os.environ['TMPDIR'] == '/home/builder/work/tmp'
    work = Path('/home/builder/work/alloy')
    root = args.evidence.absolute()
    assert root.is_relative_to(work) and root == root.resolve()
    root.mkdir(parents=True)
    out = args.runtime.resolve() if args.runtime else work / 'src/out/Release_Alloy'
    assert out.is_relative_to(work)
    runtime = root / 'run'
    runtime.mkdir(mode=0o700)
    private = root / 'private'
    private.mkdir(mode=0o700)
    env = runner.environment(private, out, dict(audio_server='unix:/unused', sink=dict(name='alloy_app'),
        wayland_display='w', xdg_runtime_dir=str(runtime)))
    assert ctypes.CDLL(None).prctl(36, 1, 0, 0, 0) == 0
    scratch = runner.ScratchTracker(os.getpid())
    compositor = audio = client = server = None
    result = dict(passed=False, scope='Cloud protected CPU source, synthetic native window and null audio only; no ark hardware acceptance')
    try:
        with (root / 'compositor.log').open('xb') as log:
            compositor = subprocess.Popen(['weston', '--backend=headless', '--renderer=pixman',
                '--width=1280', '--height=720', '--idle-time=0', '--no-config', '--socket=w'],
                env=env, stdout=log, stderr=subprocess.STDOUT)
        deadline = time.monotonic() + 20
        while not (runtime / 'w').exists():
            assert compositor.poll() is None and time.monotonic() < deadline
            time.sleep(.05)
        audio = AudioService(root / 'audio', env)
        env['PULSE_SERVER'] = audio.server
        server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        server.video = args.source.resolve() if args.source else work / 'support/m4/ark-fixture/numbered-high-1820s.mp4'
        assert server.video.is_relative_to(work)
        server.lock, server.receipts = threading.Lock(), []
        threading.Thread(target=server.serve_forever, daemon=True).start()
        client = runner.MediaClient(out, root, env, ['--wayland-window'], scratch)
        prepared = client.wait('prepared')
        assert prepared['protection'] == 'data-writes-denied' and prepared['media']
        client.wait('configured', lambda e: e['generation'] >= 2)
        client.wait('audio-state', lambda e: e['state'] == 'configured')
        client.wait('clock', lambda e: e['generation'] > 0)
        client.command('record ' + str(root / 'app') + ' 0', 'recording', lambda e: e['ok'])
        client.send(f'navigate http://127.0.0.1:{server.server_port}/player.html')
        client.wait('load', lambda e: e['status'] == 200)
        client.command('click 960 540', 'click-queued')
        client.wait('title', lambda e: e['title'] == 'M4_MEDIA_PLAYING')
        client.wait('frame', lambda e: e['numbered'])
        client.wait('pcm', lambda e: e['peak'] > .1)
        start = sync = click = time.monotonic()
        hidden = resumed = False
        hidden_window = None
        # The CPU cloud source can miss two-frame flashes. Leave enough source
        # after the analyser's five-second warmup for >=3 actual flash/beep pairs.
        # This is not the user-run duration or a hardware acceptance gate.
        while time.monotonic() - start < 30:
            now = time.monotonic()
            if args.hidden and not hidden and now - start >= 10:
                compositor.send_signal(signal.SIGSTOP)
                hidden = True
                hidden_window = [time.monotonic_ns() // 1000, None]
                hidden_counts = (len([e for e in client.events if e['event'] == 'frame']),
                                 len([e for e in client.events if e['event'] == 'pcm']))
            if hidden and not resumed and now - start >= 13:
                resumed = True
                hidden_window[1] = time.monotonic_ns() // 1000
                assert len([e for e in client.events if e['event'] == 'frame']) > hidden_counts[0]
                assert len([e for e in client.events if e['event'] == 'pcm']) > hidden_counts[1]
                compositor.send_signal(signal.SIGCONT)
            if now >= sync:
                client.send('clock'); sync = now + 1
            if now >= click:
                client.send('click 104 48'); click = now + 2
            client.pump(.05)
        client.finish()
        rows = analyze.rows(root / 'app/display.jsonl')
        shown = [r for r in rows if r['event'] == 'presentation-feedback' and r['numbered']]
        delivered = {e['number'] for e in client.events if e['event'] == 'frame' and e['numbered']}
        committed = {e['commit']: e for e in rows if e['event'] == 'surface-commit'}
        assert len(shown) > 100 and len({e['number'] for e in shown}) > 100
        assert all(e['number'] in delivered and committed[e['commit']]['number'] == e['number'] for e in shown)
        state = json.loads((root / 'app/result.json').read_text())
        decoded = analyze.recording(root / 'app')
        assert state['encoded'] and state['muxed'] and not state['failed']
        assert state['presentation_delay_us'] == 0
        assert state['source_audio_frames'] == state['playback_source_audio_frames']
        assert decoded['audio_frames'] == state['source_audio_frames'] + state['timestamp_gap_frames']
        assert decoded['decoded_frames'] == state['video_frames'] > 100
        if args.hidden:
            from guest_test_support.media.coverage import contains
            intervals = client.coverage.intervals(start * 1000000, rows[-1]['app_us'])
            assert hidden_window and hidden_window[1]
            assert not contains(intervals, hidden_window[0] + 500000, hidden_window[1] - 500000)
            assert any(row['presented_app_us'] > hidden_window[1] + 1000000 for row in shown)
            # Recording includes source references from the suppressed interval,
            # not merely the visible pictures before/after it.
            recorded = analyze.rows(root / 'app/recorded.jsonl')
            assert any(hidden_window[0] < row['ready_app_us'] < hidden_window[1] for row in recorded)
            result['hidden_window_app_us'] = hidden_window
            result['guest_frames_and_pcm_advanced_while_hidden'] = True
        result.update(passed=True, prepared=prepared, app=state, decoded=decoded,
            presentation_feedback=len(shown), picture_ids_checked=True, visibility=visibility.inspect(rows))
    finally:
        if client:
            client.close()
        if server:
            server.shutdown(); server.server_close()
        if audio:
            audio.close()
        if compositor and compositor.poll() is None:
            compositor.send_signal(signal.SIGCONT)
            compositor.terminate(); compositor.wait(timeout=10)
        result['process_cleanup'] = runner.cleanup_children()
        result['scratch_cleanup'] = scratch.finish()
        result['passed'] = bool(result['passed'] and result['process_cleanup']['passed'] and result['scratch_cleanup']['passed'])
        runner.save(root / 'result.json', result)
    assert result['passed'], result
    print('WAYLAND_MEDIA_INTEGRATION_PASS', json.dumps(dict(
        presentation_feedback=result['presentation_feedback'], decoded_frames=result['decoded']['decoded_frames'],
        source_audio_frames=result['app']['source_audio_frames'], visibility=result['visibility']['status'],
        scope=result['scope'])))


if __name__ == '__main__':
    main()
