# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Continuous timestamped numbered 1080p60 flash/beep source, generated in the guest."""
import json
from pathlib import Path
import subprocess
import time
from .numbered_av import ffmpeg_tags, FIRST_CUE_FRAME, MAX_CUES


def generate(destination: Path, seconds: int, *, numbered_beeps=False):
    destination.mkdir(parents=True, exist_ok=True)
    prefix = 'numbered-av-preamble-high' if numbered_beeps else 'numbered-high'
    assert not numbered_beeps or seconds <= 2 * MAX_CUES
    video = destination / f'{prefix}-{seconds}s.mp4'
    receipt = video.with_suffix('.json')
    if video.exists() and receipt.exists():
        data = json.loads(receipt.read_text())
        assert data['seconds'] == seconds and data['source_frames'] == seconds * 60
        return video
    # Without a validated receipt the previous attempt did not finish.
    video.unlink(missing_ok=True)
    receipt.unlink(missing_ok=True)
    filters = []
    for bit in range(32):
        if bit < 24:
            enable = f":enable='mod(floor(n/{1 << bit}),2)'"
        elif (0xa5 >> (bit - 24)) & 1:
            enable = ''
        else:
            continue
        filters.append(f'drawbox=x={bit * 8}:y=0:w=8:h=16:color=white:t=fill{enable}')
    first = FIRST_CUE_FRAME if numbered_beeps else 0
    flash = f'gte(n,{first})*lt(mod(n-{first},120),2)' if first else 'lt(mod(n,120),2)'
    filters.append(f"drawbox=x=0:y=32:w=64:h=32:color=white:t=fill:enable='{flash}'")
    # The quiet continuous carrier prevents normal audible-state hysteresis from
    # intentionally ending capture between beeps. Both pulse trains have PTS 0.
    tag = ffmpeg_tags() + '+' if numbered_beeps else ''
    shift = first / 60
    beep = f'gte(t\\,{shift})*lt(mod(t-{shift}\\,2)\\,0.02)' if first else 'lt(mod(t\\,2)\\,0.02)'
    audio = (f'aevalsrc=0.01*sin(2*PI*83*t)+{tag}'
             f'if({beep}\\,0.75*sin(2*PI*1000*t)\\,0):s=48000:d={seconds}')
    command = ['ffmpeg', '-hide_banner', '-nostdin', '-n', '-f', 'lavfi', '-i',
               f'color=black:s=1920x1080:r=60:d={seconds}', '-f', 'lavfi', '-i', audio,
               '-vf', ','.join(filters), '-c:v', 'libx264', '-preset', 'veryfast',
               '-crf', '18', '-profile:v', 'high', '-pix_fmt', 'yuv420p', '-g', '60', '-c:a', 'aac',
               '-b:a', '192k', '-ac', '2', '-movflags', '+faststart', str(video)]
    start = time.monotonic()
    with video.with_suffix('.log').open('wb') as log:
        subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, check=True,
                       timeout=max(300, seconds * 2))
    raw = subprocess.check_output(['ffprobe', '-v', 'error', '-show_streams',
                                    '-show_format', '-of', 'json', str(video)], timeout=30)
    streams = json.loads(raw)
    picture = next(s for s in streams['streams'] if s['codec_type'] == 'video')
    assert picture['width'] == 1920 and picture['height'] == 1080
    assert picture['profile'] == 'High' and picture['pix_fmt'] == 'yuv420p'
    assert picture['avg_frame_rate'] == '60/1' and int(picture['nb_frames']) == seconds * 60
    pending_receipt = receipt.with_suffix('.json.tmp')
    pending_receipt.write_text(json.dumps(dict(seconds=seconds, source_frames=seconds * 60,
        generator_seconds=time.monotonic() - start, command=command, streams=streams), indent=2) + '\n')
    pending_receipt.replace(receipt)
    return video
