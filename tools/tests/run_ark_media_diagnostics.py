#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Protected local playback and native MSE decode error, on gm-m4 only."""
import argparse
import ctypes
import functools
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
from guest_test_support.cleanup import finalize_receipt


PAGE = '''<!doctype html><title>DIAGNOSTIC_LOADING</title>
<video muted autoplay playsinline width="320" height="180"></video>
<script>
const video = document.querySelector('video');
const source = new MediaSource();
video.src = URL.createObjectURL(source);
video.addEventListener('error', () => document.title = 'DIAGNOSTIC_ERROR_' + video.error.code);
source.addEventListener('sourceopen', async () => {
  try {
    const bytes = await (await fetch('source.webm')).arrayBuffer();
    const track = source.addSourceBuffer('video/webm; codecs="vp8"');
    track.appendBuffer(bytes);
    video.requestVideoFrameCallback(() => {
      document.title = 'DIAGNOSTIC_PLAYING';
      // Let Chromium decode and display frames before forcing a native status.
      video.addEventListener('timeupdate', () => {
        if (video.currentTime >= 1 && source.readyState === 'open' && !track.updating)
          source.endOfStream('decode');
      });
    });
  } catch (error) {
    document.title = 'DIAGNOSTIC_FIXTURE_FAILED_' + error.name;
  }
}, {once: true});
</script>'''


class QuietHandler(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *_):
        pass


def is_decode_error(row):
    # Chromium media/base/pipeline_status.h: CHUNK_DEMUXER_ERROR_EOS_STATUS_DECODE_ERROR.
    return row['event'] == 'status' and row['group'] == 'PipelineStatus' and row['code'] == 17


def wait_decode_error(client, path):
    # The DOM error is posted before Chromium's next renderer media-log batch.
    # Keep the view alive and wait for the actual runner output before quitting.
    deadline = time.monotonic() + 30
    while not any(is_decode_error(json.loads(line)) for line in path.read_text().splitlines()):
        assert time.monotonic() < deadline, f'No native decode error recorded in {path}'
        client.pump()


def check_records(path, expected):
    if not expected:
        assert not path.exists() or path.stat().st_size == 0
        return []
    rows = [json.loads(line) for line in path.read_text().splitlines()]
    error = next(row for row in rows if is_decode_error(row))
    player = (error['render_process_id'], error['player_id'])
    assert all(row['time_ticks_us'] > 0 for row in rows)
    prior = {row['event']: row for row in rows[:rows.index(error)]
             if (row['render_process_id'], row['player_id']) == player}
    assert prior['kVideoTracks']['value'].lower() == 'vp8', prior
    assert prior['kVideoDecoderName']['value'], prior
    assert type(prior['kIsPlatformVideoDecoder']['value']) is bool, prior
    assert prior['kPlay']['time_ticks_us'] <= error['time_ticks_us'], prior
    assert all('http:' not in json.dumps(row) for row in rows)
    return rows


def run_case(runtime, root, url, *, enabled, expected):
    root.mkdir()
    private = root / 'private'
    private.mkdir(mode=0o700)
    env = runner.environment(private, runtime, dict(audio_server='unix:/unused', sink=dict(name='')))
    scratch = runner.ScratchTracker(os.getpid())
    result = dict(passed=False, runtime=str(runtime), opt_in=enabled)
    client = None
    try:
        client = runner.MediaClient(runtime, root, env, [], scratch, interactive=True, media_diagnostics=enabled)
        prepared = client.wait('prepared')
        assert prepared['protection'] == 'data-writes-denied', prepared
        client.wait('configured', lambda event: event['generation'] >= 2)
        after = len(client.events)
        client.command('navigate ' + url, 'navigate-queued', lambda event: event['ok'])
        client.wait('title', lambda event: event['title'] == 'DIAGNOSTIC_PLAYING', after=after)
        client.wait('title', lambda event: event['title'] == 'DIAGNOSTIC_ERROR_3', after=after)
        if expected:
            wait_decode_error(client, root / runner.DIAGNOSTIC_RESULTS)
        client.finish()
        assert not (runner.DIAGNOSTIC_PREFIX in (root / 'consumer.log').read_bytes())
        records = check_records(root / runner.DIAGNOSTIC_RESULTS, expected)
        result.update(passed=True, prepared=prepared, rows=len(records))
    finally:
        finalize_receipt(root / 'result.json', result, client=lambda: client.close() if client else None,
                         process_cleanup=runner.cleanup_children, scratch_cleanup=scratch.finish)
    assert result['passed'], result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--verify-only', action='store_true')
    args = parser.parse_args()
    assert socket.gethostname() == 'alloy-gm-m4' and os.environ['TMPDIR'] == '/home/builder/work/tmp'
    assert ctypes.CDLL(None).prctl(36, 1, 0, 0, 0) == 0
    work = Path('/home/builder/work/alloy')
    root = args.evidence.absolute()
    assert root == root.resolve() and root.is_relative_to(work / 'evidence')
    fixture = root / 'fixture'
    fixture.mkdir(parents=True)
    (fixture / 'index.html').write_text(PAGE)
    subprocess.run(['ffmpeg', '-hide_banner', '-loglevel', 'error', '-nostdin', '-n',
        '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30:duration=4', '-c:v', 'libvpx',
        str(fixture / 'source.webm')], check=True, timeout=60)
    handler = functools.partial(QuietHandler, directory=fixture)
    with http.server.ThreadingHTTPServer(('127.0.0.1', 0), handler) as server:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            url = f'http://127.0.0.1:{server.server_port}/index.html'
            out = work / 'src/out'
            run_case(out / 'Verify_Alloy', root / 'verify-off', url, enabled=False, expected=False)
            run_case(out / 'Verify_Alloy', root / 'verify-opt-in', url, enabled=True, expected=True)
            if not args.verify_only:
                run_case(out / 'Release_Alloy', root / 'release-ignores-env', url, enabled=True, expected=False)
        finally:
            server.shutdown()
            thread.join()
    print('ARK_MEDIA_DIAGNOSTICS_PASS')


if __name__ == '__main__':
    main()
