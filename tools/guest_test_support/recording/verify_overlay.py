# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later

"""Decode the T1000 fixture's page markers, PCM, and app-authored overlay."""
import argparse
from array import array
from bisect import bisect_left
from fractions import Fraction
import functools
import json
import math
import operator
from pathlib import Path
import subprocess
import sys

SCHEMA = 'alloy-t1000-overlay-v1'
RATE = 48_000
CHANNELS = 2
MARKER = 0xd3
MARKER_STRIDE = 6 * 8 * 4
FRAMES_PER_SECOND = 60  # The consumer's pictures and the page's animation frames.
MAX_OFFSET_US = 40_000
MAX_DRIFT_US = 20_000


def verify_timeline(events, attempts, pictures, origin_us, clock=None):
    """Match exact SDK receipts and independently decoded DOM transitions."""
    ids = [event['id'] for event in events]
    if ids != sorted({attempt['id'] for attempt in attempts}):
        raise ValueError('Overlay event IDs do not cover the attempted SDK actions in order.')
    by_id = {event['id']: event for event in events}
    pts = [time for time, _ in pictures]
    effects = []
    for attempt in attempts:
        event = by_id[attempt['id']]
        for field in ('view', 'surface', 'document', 'generation', 'kind', 'outcome'):
            if event[field] != attempt[field]:
                raise ValueError(f"Action {event['id']} has a different {field}.")
        if event.get('source') != attempt.get('source'):
            raise ValueError(f"Action {event['id']} has a different source.")
        if event['capture_us'] != attempt['capture_us'] or event['time_us'] != event['capture_us'] - origin_us:
            raise ValueError(f"Action {event['id']} disagrees with the app capture clock.")
        if clock is not None:
            dispatch = event['dispatch_us'] - clock['session_offset_us'] - origin_us
            if (not event['dispatch_us'] or dispatch != event['dispatch_time_us'] or
                    dispatch + clock['uncertainty_us'] < event['time_us'] or dispatch > pts[-1]):
                raise ValueError(f"Action {event['id']} disagrees with the native dispatch clock.")
        if any(event['details'].get(key) != value for key, value in attempt.get('details', {}).items()):
            raise ValueError(f"Action {event['id']} changed its typed action details.")
        if attempt.get('point') is not None and attempt['point'] != [
                event['details'].get('x'), event['details'].get('y')]:
            raise ValueError(f"Action {event['id']} changed coordinates.")
        if 'menu' in attempt:
            request, command, x, y = attempt['menu']
            if (event['details'].get('request') != str(request) or
                    json.loads(event['details']['reply'])['command'] != command or
                    event['menu_point'] != [x, y]):
                raise ValueError(f"Action {event['id']} changed its menu request or decision.")
        if 'limit_us' not in attempt:
            continue  # An auxiliary action, such as focus or pointer down.
        begin = bisect_left(pts, event['time_us'])
        end = bisect_left(pts, attempt['limit_us'] - origin_us)
        if not 0 < begin < end:
            raise ValueError(f"Action {event['id']} has no decoded pictures bracketing its time.")
        prior = pictures[begin - 1][1]
        window = [effect for _, effect in pictures[begin:end]]
        effect = attempt['effect']
        if effect is None:
            if any(observed != prior for observed in window):
                raise ValueError(f"Action {event['id']} unexpectedly changed the decoded page effect.")
        else:
            effect = tuple(effect)
            if prior == effect or effect not in window:
                raise ValueError(f"Action {event['id']} did not produce its decoded page effect.")
            effects.append(effect)
    transitions = [effect for index, (_, effect) in enumerate(pictures)
                   if index and effect != pictures[index - 1][1]]
    if transitions != effects:
        raise ValueError(f'Unexpected decoded page effects: {transitions!r}.')
    return len(events)


def probe(recording, *arguments):
    return json.loads(subprocess.check_output([
        'ffprobe', '-v', 'error', *arguments, '-of', 'json', str(recording)]))


def decode(recording, *arguments):
    return subprocess.check_output([
        'ffmpeg', '-v', 'error', '-nostdin', '-i', str(recording), *arguments, 'pipe:1'])


def stream_time_us(ticks, time_base):
    return round(int(ticks) * Fraction(time_base) * 1_000_000)


def marker(pixels):
    """The page's effect and its counter of animation frames, or None without a marker."""
    values = []
    for byte in range(6):
        values.append(sum((pixels[4 * (8 * byte + bit) + 2] > 127) << bit for bit in range(8)))
    return (tuple(values[1:5]), values[5]) if values[0] == MARKER else None


def decode_media(recording):
    video = probe(recording, '-select_streams', 'v:0', '-show_streams', '-show_frames',
                  '-show_entries', 'stream=codec_name,pix_fmt,time_base:frame=pts')
    audio = probe(recording, '-select_streams', 'a:0', '-show_streams',
                  '-show_entries', 'stream=codec_name,sample_rate,channels,start_pts,time_base')
    video_stream, = video['streams']
    audio_stream, = audio['streams']
    if (video_stream['codec_name'], video_stream['pix_fmt']) != ('h264', 'gbrp'):
        raise ValueError('Expected lossless RGB H.264 recording.')
    if (audio_stream['codec_name'], int(audio_stream['sample_rate']), audio_stream['channels']) != (
            'pcm_f32le', RATE, CHANNELS):
        raise ValueError('Expected 48 kHz stereo float PCM.')

    # Read only the marker strip; encoding keeps the full guest picture.
    raw = decode(recording, '-map', '0:v:0', '-vf', f'crop={MARKER_STRIDE}:1:0:1,format=gray',
                 '-fps_mode', 'passthrough', '-enc_time_base', video_stream['time_base'], '-f', 'rawvideo')
    if len(raw) != MARKER_STRIDE * len(video['frames']):
        raise ValueError('Decoded video frame count disagrees with Matroska timestamps.')
    pictures = []
    counters = []
    for index, frame in enumerate(video['frames']):
        found = marker(raw[index * MARKER_STRIDE:(index + 1) * MARKER_STRIDE])
        if found is None:
            if pictures:
                raise ValueError(f'Missing or invalid page marker in admitted picture {index}.')
            continue
        pts = stream_time_us(frame['pts'], video_stream['time_base'])
        if pictures and pts <= pictures[-1][0]:
            raise ValueError('Decoded picture timestamps do not advance.')
        effect, counter = found
        pictures.append((pts, effect))
        counters.append((index, counter))
    if not pictures or pictures[0][1] != (0, 0, 0, 0):
        raise ValueError('Missing initial decoded page marker.')

    pcm = array('f')
    pcm.frombytes(decode(recording, '-map', '0:a:0', '-f', 'f32le'))
    if sys.byteorder != 'little':
        pcm.byteswap()
    if not pcm or len(pcm) % CHANNELS:
        raise ValueError('Incomplete decoded PCM.')
    start = stream_time_us(audio_stream['start_pts'], audio_stream['time_base'])
    return pictures, pcm, start, counters


def audio_start_us(offset_us):
    """Where the recording shows the start of the sound: ffmpeg rounds it to a sample, and Matroska that to its tick."""
    nearest = lambda value: math.floor(value + Fraction(1, 2))
    sample = nearest(Fraction(offset_us * RATE, 1_000_000))
    return nearest(Fraction(sample * 1000, RATE)) * 1000


def audio_frame(reference_us, base_us):
    return round(Fraction((reference_us - base_us) * RATE, 1_000_000))


def gap_time_us(reference_us, recorder, origin_us):
    start = audio_frame(reference_us, recorder['audio_base_us'])
    return recorder['audio_admission_base_us'] - origin_us + round(Fraction(start * 1_000_000, RATE))


def verify_gaps(gaps, pcm, recorder, origin_us, packet_count):
    if len(gaps) != packet_count or not gaps:
        raise ValueError('Missing injected PCM gap packets in the overlay.')
    if [gap['sequence'] for gap in gaps] != list(range(gaps[0]['sequence'],
                                                     gaps[0]['sequence'] + packet_count)):
        raise ValueError('Injected PCM gap sequence is discontinuous.')
    previous_end = None
    first = None
    for gap in gaps:
        start = audio_frame(gap['reference_us'], recorder['audio_base_us'])
        if (gap['reason'] != 'injected-app-omission' or gap['frames'] <= 0 or
                gap['time_us'] != gap_time_us(gap['reference_us'], recorder, origin_us)):
            raise ValueError('Injected PCM gap is incorrectly labelled or timestamped.')
        end = start + gap['frames']
        if start <= 0 or end >= len(pcm) // CHANNELS or (previous_end is not None and start != previous_end):
            raise ValueError('Injected PCM gap is outside the decoded stream or discontinuous.')
        if any(pcm[start * CHANNELS:end * CHANNELS]):
            raise ValueError('Injected PCM gap does not decode to silence.')
        if first is None:
            first = start
        previous_end = end
    frames = sum(gap['frames'] for gap in gaps)
    if (frames != recorder['timestamp_gap_frames'] or recorder['audio_frames'] != len(pcm) // CHANNELS or
            recorder['audio_gaps'] or recorder['video_gaps']):
        raise ValueError('The recorder has unaccounted loss or a different decoded sample count.')
    before = pcm[max(0, first - 480) * CHANNELS:first * CHANNELS]
    after = pcm[previous_end * CHANNELS:(previous_end + 480) * CHANNELS]
    if not any(before) or not any(after):
        raise ValueError('Injected PCM silence is not bounded by live source audio.')
    return frames


@functools.lru_cache(maxsize=None)
def tone_wave(frequency, count):
    angular = 2 * math.pi * frequency / RATE
    return ([math.cos(index * angular) for index in range(count)],
            [math.sin(index * angular) for index in range(count)])


def tone_power(samples, frequency):
    cosine, sine = tone_wave(frequency, len(samples))
    real = sum(map(operator.mul, samples, cosine))
    imag = sum(map(operator.mul, samples, sine))
    return (real * real + imag * imag) * 2 / len(samples)


def is_tone(samples, stage):
    energy = sum(map(operator.mul, samples, samples))
    return energy >= 0.01 and tone_power(samples, 400 + 200 * stage) > 0.8 * energy


def tone_starts(samples):
    """The first sample of each stage's tone in one channel, in order."""
    # A 10 ms window has an integral number of cycles for each source tone.
    window = RATE // 100
    step = RATE // 1000
    starts = {}
    for begin in range(0, len(samples) - window + 1, step):
        # A window that is mostly a tone found before cannot be mostly another one.
        stage = next((stage for stage in range(1, 11) if stage not in starts and
                      is_tone(samples[begin:begin + window], stage)), None)
        if stage is None:
            continue
        first = next(at for at in range(max(0, begin - step + 1), begin + 1)
                     if is_tone(samples[at:at + window], stage))
        # The tone fills this window to 80% after silence, and to a little more
        # after another tone.
        starts[stage] = first + window // 10
    return starts


def shown_page_frames(counters, recorded):
    """Join each decoded page counter to the display time of its picture."""
    if not counters or len(recorded) != counters[-1][0] + 1:
        raise ValueError('The recorder receipts and the decoded pictures differ in number.')
    shown = []
    for index, counter in counters:
        if recorded[index]['index'] != index:
            raise ValueError(f'The recorder receipt of picture {index} is missing.')
        shown.append((index, recorded[index]['reference_us'], counter))
    return shown


def page_frame_moves(shown):
    """Where the page came nearer to the display (+) or fell behind it (-), in page frames.

    The page paints a counter of its animation frames. While pictures come out of
    the browser at a steady delay, it advances by one for each display frame, also
    across pictures that the recorder lost."""
    moves = []
    for (_, display_before, before), (index, display, counter) in zip(shown, shown[1:]):
        page_frames = (counter - before) & 255
        if not 0 < page_frames < 128:
            raise ValueError(f'The page counter repeats or runs backwards at picture {index}: '
                             f'{counter} after {before}.')
        if display <= display_before:
            raise ValueError(f'The display time runs backwards at picture {index}.')
        display_frames = round(Fraction((display - display_before) * FRAMES_PER_SECOND, 1_000_000))
        if page_frames != display_frames:
            moves.append((index, page_frames - display_frames))
    return moves


def verify_offsets(offsets, moves):
    """Grade sound minus picture; return the page frames taken out of the drift."""
    # Chromium may show the page one frame later than usual, and catch up again,
    # with sound, recorder and clocks in order. One such move is no drift. More
    # of them are a picture path that does not keep up.
    if sum(abs(frames) for _, frames in moves) > 1:
        named = ', '.join(f"{abs(frames)} {'gained' if frames > 0 else 'lost'} at picture {index}"
                          for index, frames in moves)
        raise ValueError(f'More than one page frame gained or lost between the first and the last tone: {named}.')
    gained = sum(frames for _, frames in moves)
    # Stage 10 starts the audio graph with a trusted gesture. Its effect is
    # verified in both streams, but its startup delay is not steady-state sync.
    steady = [offsets[stage] for stage in range(1, 10)]
    drift = steady[-1] - steady[0] - round(Fraction(gained * 1_000_000, FRAMES_PER_SECOND))
    if max(map(abs, steady)) > MAX_OFFSET_US or abs(drift) > MAX_DRIFT_US:
        raise ValueError(f'Decoded A/V offset or drift outside acceptance limits: {offsets}, '
                         f'page frames gained {gained}.')
    return gained


def verify_tones(pictures, pcm, audio_start, shown):
    first_tone = {stage: audio_start + start * 1_000_000 // RATE
                  for stage, start in tone_starts(pcm[::CHANNELS]).items()}
    first_picture = {}
    positions = {}
    for position, (pts, effect) in enumerate(pictures):
        if effect[0]:
            first_picture.setdefault(effect[0], pts)
            positions.setdefault(effect[0], position)
    if list(first_tone) != list(first_picture) or not first_picture:
        raise ValueError('Decoded PCM tone order disagrees with decoded page transitions.')
    offsets = {stage: first_tone[stage] - pts for stage, pts in first_picture.items()}
    moves = page_frame_moves(shown[positions[1]:positions[9] + 1])
    return offsets, verify_offsets(offsets, moves)


def verify(recording_dir, attempts_path, overlay_path=None):
    overlay_path = overlay_path or recording_dir / 'overlay.jsonl'
    with overlay_path.open() as source:
        header, *records = map(json.loads, source)
    if header.get('schema') != SCHEMA or header.get('type') != 'clock':
        raise ValueError('Missing overlay clock schema.')
    recorder = json.loads((recording_dir / 'result.json').read_text())
    origin = min(recorder['video_base_us'], recorder['audio_admission_base_us'])
    if header['origin_app_us'] != origin or header.get('clock') != 'app-monotonic-us':
        raise ValueError('Overlay and recorder origins disagree.')
    if any(row['type'] not in ('interaction', 'pcm-gap', 'recorder-loss') for row in records):
        raise ValueError('Unrecognized overlay record.')
    if any(row['type'] == 'recorder-loss' for row in records):
        raise ValueError('The recorder reported unexpected loss.')
    attempts = json.loads(attempts_path.read_text())
    pictures, pcm, audio_start, counters = decode_media(recording_dir / 'recording.mkv')
    with (recording_dir / 'recorded.jsonl').open() as source:
        shown = shown_page_frames(counters, [json.loads(line) for line in source])
    events = [row for row in records if row['type'] == 'interaction']
    gaps = [row for row in records if row['type'] == 'pcm-gap']
    count = verify_timeline(events, attempts['interactions'], pictures, origin, header)
    if audio_start != audio_start_us(recorder['audio_admission_base_us'] - origin):
        raise ValueError('Decoded PCM starts outside its mux timestamp tick.')
    target = {(row['view'], row['document']) for row in [*events, *gaps]}
    if len(target) != 1:
        raise ValueError('Overlay actions and PCM gap do not belong to one view and document.')
    offsets, page_frames_gained = verify_tones(pictures, pcm, audio_start, shown)
    return dict(interactions=count, rejected=sum(row['outcome'].startswith('rejected:') for row in events),
                picture_markers=len(pictures), pcm_frames=len(pcm) // CHANNELS,
                gap_packets=len(gaps), gap_frames=verify_gaps(gaps, pcm, recorder, origin, attempts['gap_packets']),
                av_offsets_us=offsets, page_frames_gained=page_frames_gained)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('recording_dir', type=Path)
    parser.add_argument('--attempts', required=True, type=Path)
    parser.add_argument('--overlay', type=Path)
    args = parser.parse_args()
    try:
        result = verify(args.recording_dir, args.attempts, args.overlay)
    except (ValueError, KeyError, OSError, subprocess.CalledProcessError) as error:
        parser.exit(1, f'OVERLAY_REJECTED: {error}\n')
    print('GUEST_T1000_OVERLAY_PASS', json.dumps(result))


if __name__ == '__main__':
    main()
