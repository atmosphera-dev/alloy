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
import sys
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import ark_media_test as runner
from guest_media_probe import Handler
from guest_test_support.cleanup import finalize_receipt, stop_process
from guest_test_support.media import analyze, suppression, visibility
from guest_test_support.media.devices import AudioService


def presented_geometry(client, width, height, scale, after):
    keys = ('width', 'height', 'scale')
    matches = lambda event: tuple(event[key] for key in keys) == (width, height, scale)
    window = client.wait('window-configure', matches, after=after)
    after = client.events.index(window) + 1
    evidence = {}

    def matches_feedback(feedback):
        # A document change may retire the first matching configure before it
        # paints, and the compositor can discard a commit before presentation.
        configured = commit = None
        for event in client.events[after:]:
            if event is feedback:
                break
            if event['event'] == 'configured' and matches(event) and event['generation'] == feedback['generation']:
                configured = event
            if configured and event['event'] == 'surface-commit' and event['commit'] == feedback['commit']:
                commit = event
        if not commit or not commit['source_update']:
            return False
        evidence.update(configured=configured, commit=commit)
        return True

    shown = client.wait('presentation-feedback', matches_feedback, after=after)
    commit = evidence['commit']
    assert (commit['buffer_width'], commit['buffer_height'], commit['buffer_scale']) == (
        width * scale, height * scale, scale), commit
    return dict(window=window, feedback=shown, **evidence)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--runtime', type=Path)
    parser.add_argument('--source', type=Path)
    parser.add_argument('--hidden', action='store_true')
    parser.add_argument('--resize', action='store_true', help='use a headless Sway output to change scale during playback')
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
    compositor = audio = client = server = server_thread = None
    result = dict(passed=False, scope='Cloud protected CPU source, synthetic native window and null audio only; no ark hardware acceptance')
    if args.resize:
        config = root / 'sway.conf'
        config.write_text('xwayland disable\noutput HEADLESS-1 mode 1280x800\ndefault_border none\n')
        env.update(WLR_BACKENDS='headless', WLR_HEADLESS_OUTPUTS='1', WLR_RENDERER='pixman')
        launch = ['sway', '--unsupported-gpu', '-c', str(config)]
    else:
        config = root / 'weston.ini'
        config.write_text('[core]\nrepaint-window=16\n')
        launch = ['weston', '--backend=headless', '--renderer=pixman', '--shell=kiosk-shell.so',
            '--width=1280', '--height=800', '--idle-time=0', '--config=' + str(config), '--socket=w']
    try:
        with (root / 'compositor.log').open('xb') as log:
            compositor = subprocess.Popen(launch, env=env, stdout=log, stderr=subprocess.STDOUT)
        deadline = time.monotonic() + 20
        while True:
            display = next((p for p in runtime.glob('wayland-*' if args.resize else 'w') if p.is_socket()), None)
            ipc = next((p for p in runtime.glob('sway-ipc.*.sock') if p.is_socket()), None)
            if display and (not args.resize or ipc):
                env['WAYLAND_DISPLAY'] = display.name
                break
            assert compositor.poll() is None and time.monotonic() < deadline
            time.sleep(.05)
        audio = AudioService(root / 'audio', env)
        env['PULSE_SERVER'] = audio.server
        server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        server.video = args.source.resolve() if args.source else work / 'support/m4/ark-fixture/numbered-high-1820s.mp4'
        assert server.video.is_relative_to(work)
        server.lock, server.receipts = threading.Lock(), []
        server_thread = threading.Thread(target=server.serve_forever, daemon=True)
        server_thread.start()
        client = runner.MediaClient(out, root, env, ['--wayland-window'], scratch)
        prepared = client.wait('prepared')
        assert prepared['protection'] == 'data-writes-denied' and prepared['media']
        client.wait('configured', lambda e: e['generation'] >= 2)
        client.wait('audio-state', lambda e: e['state'] == 'configured')
        client.wait('clock', lambda e: e['generation'] > 0)
        after = len(client.events)
        client.command('record ' + str(root / 'app') + ' 0', 'recording', lambda e: e['ok'])
        client.send(f'navigate http://127.0.0.1:{server.server_port}/player.html')
        client.wait('load', lambda e: e['status'] == 200)
        result['initial_geometry'] = presented_geometry(client, 1280, 800, 1, after)
        client.command(client.fixture_click_command(960, 540), 'click-queued')
        client.wait('title', lambda e: e['title'] == 'M4_MEDIA_PLAYING')
        client.wait('frame', lambda e: e['numbered'])
        client.wait('pcm', lambda e: e['peak'] > .1)
        if args.resize:
            after = len(client.events)
            subprocess.run(['swaymsg', '-s', str(ipc), 'output HEADLESS-1 scale 2'], env=env, check=True)
            resized = presented_geometry(client, 640, 400, 2, after)
            assert resized['configured']['generation'] > result['initial_geometry']['configured']['generation']
            after = len(client.events)
            response = client.command(client.fixture_click_command(104, 48), 'click-queued')
            client.wait('interaction', lambda e: e['kind'] == 'pointer' and e['id'] == response['id'] and
                e['outcome'] == 'accepted', after=after)
            client.wait('presentation-feedback', lambda e: e['numbered'] and e['response'] and
                e['generation'] == resized['configured']['generation'], after=after)
            client.wait('pcm', lambda e: e['peak'] > .1, after=after)
            result['resized_geometry'] = resized
        start = sync = click = time.monotonic()
        hidden = resumed = False
        hidden_window = None
        # The CPU cloud source can miss two-frame flashes. Leave enough source
        # after the analyser's five-second warmup for >=3 actual flash/beep pairs.
        # This is not the user-run duration or a hardware acceptance gate.
        while time.monotonic() - start < 30:
            now = time.monotonic()
            if args.hidden and not hidden and now - start >= 10:
                hidden_window = [suppression.hide(compositor), None]
                hidden = True
                hidden_counts = (len([e for e in client.events if e['event'] == 'frame']),
                                 len([e for e in client.events if e['event'] == 'pcm']))
            if hidden and not resumed and now - start >= 13:
                resumed = True
                assert len([e for e in client.events if e['event'] == 'frame']) > hidden_counts[0]
                assert len([e for e in client.events if e['event'] == 'pcm']) > hidden_counts[1]
                hidden_window[1] = suppression.show(compositor)
            if now >= sync:
                client.send('clock'); sync = now + 1
            if now >= click:
                client.send(client.fixture_click_command(104, 48)); click = now + 2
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
        shed = sum(e['shed_frames'] for e in client.events if e['event'] == 'live-audio-shed')
        assert state['playback_live_shed_frames'] == shed
        assert state['source_audio_frames'] == state['playback_source_audio_frames'] + shed
        assert decoded['audio_frames'] == state['source_audio_frames'] + state['timestamp_gap_frames']
        assert decoded['decoded_frames'] == state['video_frames'] > 100
        if args.hidden:
            assert hidden_window and hidden_window[1]
            result['suppression'] = suppression.assert_classified(rows, *hidden_window)
            # Recording includes source references from the suppressed interval,
            # not merely the visible pictures before/after it.
            recorded = analyze.rows(root / 'app/recorded.jsonl')
            assert any(hidden_window[0] < row['ready_app_us'] < hidden_window[1] for row in recorded)
            result['hidden_window_app_us'] = hidden_window
            result['guest_frames_and_pcm_advanced_while_hidden'] = True
        result.update(passed=True, prepared=prepared, app=state, decoded=decoded,
            presentation_feedback=len(shown), picture_ids_checked=True, visibility=visibility.inspect(rows))
    finally:
        finalize_receipt(root / 'result.json', result,
            client=lambda: client.close() if client else None,
            http_shutdown=lambda: server.shutdown() if server_thread and server_thread.is_alive() else None,
            http_close=lambda: server.server_close() if server else None,
            audio=lambda: audio.close() if audio else None,
            compositor=lambda: stop_process(compositor, resume=True, timeout=10),
            process_cleanup=runner.cleanup_children, scratch_cleanup=scratch.finish)
    if not result['passed']:
        return 1
    print('WAYLAND_MEDIA_INTEGRATION_PASS', json.dumps(dict(
        presentation_feedback=result['presentation_feedback'], decoded_frames=result['decoded']['decoded_frames'],
        source_audio_frames=result['app']['source_audio_frames'], visibility=result['visibility']['status'],
        scope=result['scope'])))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
