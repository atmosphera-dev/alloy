#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Observe app-bound PCM and source timing through the translated guest SDK."""
import argparse
from contextlib import ExitStack
import http.server
import json
import os
from pathlib import Path
import subprocess
import threading
import time

from guest_test_support.media.client import Client
from guest_test_support.media.generate import generate
from guest_test_support.media import analyze
from guest_test_support.media import youtube
from workspace import validate_output, workspace_path

REPO = Path(__file__).resolve().parents[1]
WORK = workspace_path(REPO)


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        path = self.path.split('?', 1)[0]
        if path == '/source.mp4':
            file, content_type = self.server.video, 'video/mp4'
        elif path == '/player.html':
            file, content_type = REPO / 'tools/guest_test_support/media/player.html', 'text/html'
        else:
            self.send_error(404)
            return
        body = file.read_bytes()
        self.send_response(200)
        self.send_header('Content-Type', content_type)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        if self.path != '/source-report':
            self.send_error(404)
            return
        size = int(self.headers['Content-Length'])
        value = json.loads(self.rfile.read(size))
        value['app_receive_monotonic_ns'] = time.monotonic_ns()
        with self.server.lock:
            self.server.receipts.append(value)
        self.send_response(204)
        self.end_headers()


def local_video_receipt(result):
    delivered = result['unique_delivered']
    presented = result['presentation']['unique_frames']
    recorded = result['recording']['unique_frames']
    gaps = result['app']['video_gaps']
    assert delivered > 0 and presented > 0 and recorded > 0 and gaps == 0, (
        delivered, presented, recorded, gaps)
    return dict(available=True, source='local', transport='CPU-shared-memory', gpu_proof=False,
                delivered_unique=delivered, presented_unique=presented, recorded_unique=recorded,
                decoded_frames=result['recording']['decoded_frames'], video_gaps=gaps)


def pcm(out, evidence, seconds, playback=False, stress=False, *, video_only=False):
    source = generate(WORK / 'support/m4/media', max(90 if stress else 20, seconds + 20),
                      numbered_beeps=playback)
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    server.video = source
    server.lock = threading.Lock()
    server.receipts = []
    with ExitStack() as resources:
        def save_receipts():
            (evidence / 'source-receipts.json').write_text(json.dumps(server.receipts, indent=2) + '\n')

        resources.callback(save_receipts)
        resources.callback(server.server_close)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        resources.callback(thread.join, timeout=5)
        resources.callback(server.shutdown)
        client = Client(out, evidence, playback)
        resources.callback(client.dispose)
        assert client.wait('prepared')['media'] is True
        client.wait('configured', lambda v: v['width'] == 1920 and v['generation'] >= 2)
        client.wait('audio-state', lambda v: v['state'] == 'configured')
        client.wait('clock', lambda v: v['generation'] > 0)
        if playback:
            client.send('record ' + str(evidence / 'app'))
            client.wait('recording', lambda v: v['ok'])
            client.wait('clock', lambda v: v['generation'] > 0)
        client.send(f'navigate http://127.0.0.1:{server.server_port}/player.html')
        client.wait('load', lambda v: v['status'] == 200)
        client.send('click 960 540')
        client.wait('title', lambda v: v['title'] == 'M4_MEDIA_PLAYING')
        audio = client.wait('pcm', lambda v: v['peak'] > 0.1)
        image = client.wait('frame', lambda v: v['numbered'])
        assert image['has_reference'], image
        assert audio['rate'] == 48000 and audio['channels'] == 2 and audio['frames'] == 480, audio
        assert audio['source_us'] > audio['reference_us'], audio
        if playback:
            deadline = time.monotonic() + seconds + 10
            sync = click = time.monotonic()
            while time.monotonic() < deadline:
                now = time.monotonic()
                if now >= sync:
                    client.send('clock'); sync = now + 1
                if now >= click:
                    client.send('click 104 48'); click = now + 5
                client.pump(0.05)
        else:
            client.run_for(seconds)
        origins = [v['source_us'] - v['reference_us'] for v in client.events if v['event'] == 'pcm']
        assert origins and max(origins) - min(origins) <= 1, origins[:10]
        stress_result = None
        if stress:
            def held():
                after = len(client.events)
                client.send('held')
                done = client.wait('held-complete', after=after)
                values = [v for v in client.events[after:] if v['event'] == 'held-pcm']
                assert len(values) == done['references']
                assert all(v['expected'] == v['actual'] for v in values), values
                return values
            client.command('retain on', 'retaining', lambda v: v['on'])
            deadline = time.monotonic() + 10
            while True:
                values = held()
                if len(values) == 128:
                    break
                assert len(values) < 128 and time.monotonic() < deadline, len(values)
                client.run_for(.1)
            latest = max(v['sequence'] for v in values)
            after = len(client.events)
            gap = client.wait('audio-state', lambda v: v['state'] == 'gap' and v['dropped_frames'] > 0, after=after)
            client.command('retain off', 'retaining', lambda v: not v['on'])
            client.command('release presentation', 'released', lambda v: v['references'] == 64)
            assert len(held()) == 64
            after = len(client.events)
            client.run_for(.4)
            assert not any(v['event'] == 'pcm' and v['sequence'] > latest for v in client.events[after:])
            client.command('release recorder', 'released', lambda v: v['references'] == 64)
            recovered = client.wait('pcm', lambda v: v['sequence'] > latest and v['dropped_frames'] > 0, after=after)
            client.command('stall-media on', 'stalling', lambda v: v['on'])
            client.run_for(.3)
            after = len(client.events)
            client.send(f'navigate http://127.0.0.1:{server.server_port}/player.html?replacement')
            replacement = client.wait('load', lambda v: v['status'] == 200 and v['document'] > audio['document'], after=after)
            client.command('stall-media off', 'stalling', lambda v: not v['on'])
            client.send('click 960 540')
            fresh = client.wait('pcm', lambda v: v['document'] == replacement['document'] and v['peak'] > .1, after=after)
            assert fresh['generation'] > recovered['generation']
            after = len(client.events)
            client.run_for(.5)
            assert all(v['document'] == fresh['document'] for v in client.events[after:] if v['event'] == 'pcm')
            # Retain samples past complete native teardown, then inspect their bytes.
            client.command('retain on', 'retaining', lambda v: v['on'])
            client.run_for(.1)
            client.command('retain off', 'retaining', lambda v: not v['on'])
            retained = held(); assert retained
            client.command('close', 'closed', lambda v: v['reason'] == 'closed')
            after_close = held()
            assert len(after_close) == len(retained)
            stress_result = dict(full_pool_references=128, gap=gap, recovered=recovered,
                replacement=fresh, retained_references=len(retained),
                readable_after_native_close=len(after_close))
        result = dict(audio_packets=len([v for v in client.events if v['event'] == 'pcm']),
            unique_delivered=len({v['number'] for v in client.events if v['event'] == 'frame' and v['numbered']}),
            first_pcm=audio, first_frame=image, source=server.receipts,
            scope='PCM/source-time bring-up, not presentation/recording or A/V acceptance')
        if stress_result:
            result['stress'] = stress_result
        client.finish()
        if playback:
            app = evidence / 'app'
            result['app'] = json.loads((app / 'result.json').read_text())
            assert result['app']['encoded'] and result['app']['muxed'] and not result['app']['failed']
            result['presentation'] = analyze.presentation(app, numbered_cues=True)
            result['recording'] = analyze.recording(app, numbered_cues=True, monotonic_numbers=video_only)
            assert result['recording']['audio_frames'] == sum(v['frames'] for v in client.events
                if v['event'] == 'pcm') + result['app']['timestamp_gap_frames']
            assert not result['app']['audio_gaps'] and not result['app']['video_gaps']
            result['scope'] = 'CPU/shared-memory virtual display/private audio, decoded app recording'
            result['steady_seconds_requested'] = seconds
            # Persist measured failures too, before asserting acceptance.
            (evidence / 'measured.json').write_text(json.dumps(result, indent=2) + '\n')
            if video_only:
                return local_video_receipt(result)
            for consumer in ('presentation', 'recording'):
                av = result[consumer]['av']
                assert av is not None, (consumer, result[consumer].get('error'))
                assert av['max_abs_offset_us'] <= 40000, (consumer, av)
                assert abs(av['drift_change_us']) <= 20000, (consumer, av)
            result['input'] = analyze.input_latency(client.events, app)
        return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--check', choices=('pcm', 'pcm-stress', 'av-input', 'video'), required=True)
    parser.add_argument('--seconds', type=int, default=10)
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--source', choices=('youtube', 'local'), default='youtube')
    parser.add_argument('--youtube-url', default='https://www.youtube.com/watch?v=aqz-KE-bpKQ')
    args = parser.parse_args()
    out = args.out.absolute()
    validate_output(WORK, out, REPO)
    assert args.seconds > 0
    evidence = args.evidence.absolute()
    assert evidence.resolve() == evidence and evidence.is_relative_to(WORK)
    evidence.mkdir(parents=True, exist_ok=False)
    if args.check == 'video' and args.source == 'local':
        result = pcm(out, evidence, args.seconds, playback=True, video_only=True)
    elif args.check == 'video':
        client = Client(out, evidence, playback=True)
        try:
            result = youtube.run(client, evidence, args.youtube_url, args.seconds)
        finally:
            client.dispose()
    else:
        result = pcm(out, evidence, args.seconds, args.check == 'av-input', args.check == 'pcm-stress')
    (evidence / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    marker = 'GUEST_CPU_VIDEO_DATA' if args.check == 'video' else (
        'GUEST_CPU_AV_PASS' if args.check == 'av-input' else 'GUEST_PCM_SOURCE_PASS')
    print(marker, json.dumps(result), flush=True)


if __name__ == '__main__':
    main()
