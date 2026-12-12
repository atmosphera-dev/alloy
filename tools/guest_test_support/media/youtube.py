# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Real-site CPU data point. Read player-visible stats from app-owned pixels."""
import json
from pathlib import Path
import re
import subprocess
import time


def snapshot(client, root: Path, name):
    raw = root / (name + '.bgra')
    value = client.command('snapshot ' + str(raw), 'snapshot', lambda v: v['ok'])
    image = root / (name + '.png')
    subprocess.run(['ffmpeg', '-v', 'error', '-nostdin', '-n', '-f', 'rawvideo',
        '-pixel_format', 'bgra', '-video_size', f'{value["width"]}x{value["height"]}',
        '-i', str(raw), '-frames:v', '1', str(image)], check=True, timeout=30)
    text = subprocess.check_output(['tesseract', str(image), 'stdout'],
        stderr=subprocess.DEVNULL, text=True, timeout=30)
    image.with_suffix('.txt').write_text(text)
    return image, text


def stats(text):
    # The first Current/Optimal resolution is the actually selected source, not
    # merely the optimum offered by the site. Preserve raw text for inspection.
    lines = text.splitlines()
    mode = None
    for index, line in enumerate(lines):
        if 'current' in line.lower() and ('optimal' in line.lower() or 'res' in line.lower()):
            match = re.search(r'(\d+)\s*[xX]\s*(\d+)\s*[@aA]\s*(\d+)', ' '.join(lines[index:index + 2]))
            if match:
                mode = tuple(map(int, match.groups()))
                break
    frames = re.search(r'(\d+)\s+dropped\s+(?:of|out of)\s+(\d+)', text, re.I)
    return dict(selected_mode=mode,
                source_dropped=int(frames[1]) if frames else None,
                source_total=int(frames[2]) if frames else None)


def run(client, evidence, url, seconds):
    result = dict(url=url, transport='CPU-shared-memory', gpu_proof=False,
                  available=False, seconds=seconds)
    client.wait('prepared', lambda v: v['media'])
    client.wait('configured', lambda v: v['width'] == 1920 and v['generation'] >= 2)
    client.wait('audio-state', lambda v: v['state'] == 'configured')
    after = len(client.events)
    navigation = client.command('navigate ' + url, 'navigate-queued', lambda v: v['ok'])
    # The live document may paint a refusal while a subresource still holds up
    # the terminal navigation receipt. Grade refusal from actual pixels, not
    # from presence or absence of that receipt.
    picture = client.wait('frame', lambda v: v['document'] > 0, after=after, timeout=120)
    client.run_for(15)
    image, text = snapshot(client, evidence, 'youtube-initial')
    result['initial_capture'] = str(image)
    lower = text.lower()
    if ('not a bot' in lower or 'unusual traffic' in lower or
        "video isn't available" in lower or 'video is unavailable' in lower):
        result.update(reason='site-refused-playback', player_text=text)
        return result
    client.wait('load', lambda v: v['request'] == navigation['request'] and
                v['document'] == picture['document'], after=after, timeout=120)
    client.command('click 640 380', 'click-queued')
    client.run_for(10)
    client.command('right-click 640 380', 'click-queued')
    client.run_for(1)
    image, text = snapshot(client, evidence, 'youtube-menu')
    # Keep the actual full frame and OCR positions. If the site changes its
    # menu, report pending UI selection rather than guess a lower quality.
    table = subprocess.check_output(['tesseract', str(image), 'stdout', 'tsv'],
        stderr=subprocess.DEVNULL, text=True, timeout=30)
    (evidence / 'youtube-menu.tsv').write_text(table)
    target = None
    for line in table.splitlines()[1:]:
        fields = line.split('\t')
        if len(fields) == 12 and fields[11].lower() == 'stats':
            target = int(fields[6]) + int(fields[8]) // 2, int(fields[7]) + int(fields[9]) // 2
    if target is None:
        result.update(reason='needs-player-stats-selection', player_text=text)
        return result
    client.command(f'click {target[0]} {target[1]}', 'click-queued')
    client.run_for(2)
    image, text = snapshot(client, evidence, 'youtube-stats-before')
    before = stats(text)
    result.update(before=before, stats_capture=str(image))
    if before['selected_mode'] != (1920, 1080, 60):
        result.update(reason='needs-explicit-1080p60-selection', player_text=text)
        return result
    client.command('record ' + str(evidence / 'app'), 'recording', lambda v: v['ok'])
    began = time.monotonic(); after = len(client.events); sync = began
    while time.monotonic() - began < seconds:
        if time.monotonic() >= sync:
            client.send('clock'); sync = time.monotonic() + 1
        client.pump(.05)
    image, text = snapshot(client, evidence, 'youtube-stats-after')
    end = stats(text)
    assert end['selected_mode'] == (1920, 1080, 60), end
    client.finish()
    from .analyze import has_picture_identity, rows
    presented = filter(has_picture_identity, rows(evidence / 'app/presented.jsonl'))
    recorded = rows(evidence / 'app/recorded.jsonl')
    delivery = [v for v in client.events[after:] if v['event'] == 'frame']
    audio = [v for v in client.events[after:] if v['event'] == 'pcm']
    result.update(available=True, after=end,
        delivered_unique=len({v['content_hash'] for v in delivery}),
        presented_unique=len({v['content_hash'] for v in presented}),
        recorded_unique=len({v['content_hash'] for v in recorded}),
        source_frames=(end['source_total'] - before['source_total'])
            if end['source_total'] is not None and before['source_total'] is not None else None)
    if len(audio) >= 2 and audio[0]['generation'] == audio[-1]['generation']:
        result['audio_timestamp_drift_us'] = (audio[-1]['reference_us'] - audio[0]['reference_us'] -
            (audio[-1]['first_sample'] - audio[0]['first_sample']) * 1000000 / audio[0]['rate'])
    result['drift_scope'] = 'source timestamp/sample-clock drift; natural-content lip sync is not a flash/beep ground truth'
    (evidence / 'youtube-data-point.json').write_text(json.dumps(result, indent=2) + '\n')
    return result
