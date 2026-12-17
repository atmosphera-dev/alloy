# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Inspect decoded recordings and app presentation/audio-device observations."""
from array import array
import bisect
from contextlib import nullcontext
from fractions import Fraction
import json
from pathlib import Path
import statistics
import subprocess
from typing import NamedTuple
from .coverage import contains, complement, merged
from . import mux_timing, numbered_av
from .receipts import MonitorSamples


def audio_invalid_intervals(root, end_app_us, *, observations=None):
    if observations is None:
        path = root / 'audio-observations.jsonl'
        if not path.exists():
            return []
        observations = rows(path)
    invalid = []
    for channel in ('playback', 'monitor'):
        previous, start = None, None
        for row in (row for row in observations if row['channel'] == channel):
            if row['status'] != 'ready' and start is None:
                start = previous['app_us'] if previous else row['app_us']
            elif row['status'] == 'ready' and start is not None:
                invalid.append((start, row['app_us']))
                start = None
            previous = row
        if start is not None:
            invalid.append((start, end_app_us))
    return merged(invalid)


def rows(path):
    with Path(path).open() as source:
        return [json.loads(line) for line in source if line.strip()]


def has_picture_identity(row):
    """Select rows with decoded content, including valid unnumbered pictures."""
    return not row.get('identity_missing', False)


def presentation_references(pictures):
    """Check actual feedback against source references, including clock bounds."""
    assert pictures, 'no actual presentation feedback'
    margins = [row['app_us'] - row['mapping_uncertainty_us'] - row['reference_app_us']
               for row in pictures]
    assert all(row['reference_app_us'] > 0 for row in pictures), 'missing app-domain source reference'
    return dict(passed=min(margins) >= 0, presentations=len(pictures),
                early_presentations=sum(value < 0 for value in margins),
                min_reference_margin_us=min(margins), max_reference_margin_us=max(margins),
                scope='All actual presented pictures; source and presentation mapping uncertainties retained')


def observed_flashes(pictures, audio_start, audio_end):
    """Require audio coverage, never infer it from the last detected beep.

    Pictures may outlive source PCM during close. Exclude only events outside
    its independently measured half-open interval, not unmatched interior events.
    """
    assert audio_start < audio_end
    found, excluded, previous = [], [], False
    for time, flash in pictures:
        if flash and not previous:
            (found if audio_start <= time < audio_end else excluded).append(time)
        previous = flash
    return found, excluded


def pulse_samples(samples, rate=48000, channels=1):
    # Fixture pulses recur every two seconds. A one-second refractory interval
    # groups a pulse's individual carrier cycles, not independent source events.
    found, previous = [], -rate
    for frame in range(0, len(samples) // channels):
        if abs(samples[frame * channels]) > 0.12 and frame - previous >= rate:
            found.append(frame)
            previous = frame
    return found


def pair(video, audio, warmup=5, valid_intervals=None, allow_partial=False):
    if (valid_intervals is not None or allow_partial) and (not video or not audio):
        return None
    assert video and audio, 'no decoded flash/beep observations'
    origin = max(video[0], audio[0])
    pairs = []
    for flash in video:
        if flash < origin + warmup:
            continue
        index = bisect.bisect_left(audio, flash)
        candidates = audio[max(0, index - 1):index + 1]
        if not candidates:
            continue
        beep = min(candidates, key=lambda point: abs(point - flash))
        if valid_intervals is not None and not contains(valid_intervals, min(beep, flash) * 1000000,
                                                       max(beep, flash) * 1000000):
            continue
        assert abs(beep - flash) < 0.5, ('unpaired flash', flash, beep)
        pairs.append((flash, (flash - beep) * 1000000))
    if (valid_intervals is not None or allow_partial) and len(pairs) < 3:
        return None
    assert len(pairs) >= 3, pairs
    width = min(10, max(1, len(pairs) // 4))
    first = statistics.median(value for _, value in pairs[:width])
    last = statistics.median(value for _, value in pairs[-width:])
    return dict(pairs=len(pairs), max_abs_offset_us=max(abs(v) for _, v in pairs),
        first_offset_us=first, last_offset_us=last, drift_change_us=last - first,
        observed_span_seconds=pairs[-1][0] - pairs[0][0], offsets=pairs)


def legacy_recording_metrics(supplied, decoded, beep_samples, audio_frames, audio_reference,
                             encoder_base, mux_base):
    """Reconstruct compositor-based file PTS, on the same decoded content."""
    video_reference = supplied[0]['reference_us']
    origin = min(video_reference, audio_reference)
    microsecond = Fraction(1, 1_000_000)
    offset = mux_timing.rescale(video_reference - origin, microsecond, encoder_base)
    moments = []
    for row, (_, _, flash) in zip(supplied, decoded):
        encoded = mux_timing.rescale(row['reference_us'] - video_reference, microsecond, encoder_base)
        pts = mux_timing.rescale(encoded + offset, encoder_base, mux_base)
        moments.append((float(pts * mux_base), flash))
    sample_base = Fraction(1, 48000)
    audio_offset = mux_timing.rescale(audio_reference - origin, microsecond, sample_base)
    audio_tick = mux_timing.rescale(audio_offset, sample_base, mux_base)
    start = float(audio_tick * mux_base)
    flashes, _ = observed_flashes(moments, start, start + audio_frames / 48000)
    return pair(flashes, [start + sample / 48000 for sample in beep_samples])


def read_av_metric(measure, *args):
    # Matching failures are evidence, not a reason to discard another lane.
    try:
        return {'av': measure(*args)}
    except AssertionError as error:
        return {'av': None, 'error': str(error)}


def numbered_metrics(pictures, samples, onsets, at, coverage):
    """Keep decoded cue receipts even when obtaining a verdict fails."""
    receipt = dict(flash_cues=[], beep_cues=[])
    try:
        receipt['flash_cues'] = numbered_av.flash_cues(pictures)
        for cue, sample in numbered_av.beep_cues(samples, 2, onsets=onsets):
            point = at(sample)
            assert point is not None, ('no timestamp for decoded beep onset', cue, sample)
            receipt['beep_cues'].append((cue, point))
    except AssertionError as error:
        return dict(receipt, av=None, error=str(error))
    return dict(receipt, **read_av_metric(numbered_av.pair_cues, receipt['flash_cues'], receipt['beep_cues'], coverage))


def pair_live_cues(flashes, beeps, audio_coverage, valid_intervals, warmup=5):
    """Join before applying the app-clock mask; a masked pair is not missing."""
    video = dict(flashes)
    audio = {}
    for cue, at in beeps:
        audio.setdefault(cue, []).append(at)
    start, end = audio_coverage
    origin = min(video.values(), default=start)
    offsets, excluded, missing_beep, missing_flash, repeated_beep = [], [], [], [], []

    def valid(first, last):
        return valid_intervals is None or contains(valid_intervals, first * 1_000_000, last * 1_000_000)

    for cue in sorted(video.keys() | audio.keys()):
        flash, times = video.get(cue), audio.get(cue, [])
        if flash is not None and times:
            matches = [at for at in times if at is not None and flash >= origin + warmup
                       and valid(min(flash, at), max(flash, at))]
            if len(matches) > 1:
                repeated_beep.append(cue)
            if matches:
                offsets.append((cue, flash, (flash - matches[0]) * 1_000_000))
            else:
                excluded.append(cue)
        else:
            at = flash if flash is not None else next((at for at in times if at is not None), None)
            if at is not None and max(start, origin + warmup) <= at < end and valid(at, at):
                (missing_beep if flash is not None else missing_flash).append(cue)
            else:
                excluded.append(cue)
    offsets.sort(key=lambda entry: entry[1])
    return dict(av=numbered_av.cue_statistics(offsets) if offsets else None,
                excluded_cue_ids=excluded, missing_flash_ids=missing_flash,
                missing_beep_ids=missing_beep, repeated_beep_ids=repeated_beep)


def live_numbered_metrics(pictures, samples, onsets, monitor_times, coverage, valid_intervals):
    """Keep waveform IDs even when an onset has no usable monitor clock."""
    flashes, beeps, errors = [], [], []
    try:
        flashes = numbered_av.flash_cues(pictures)
    except AssertionError as error:
        errors.append(str(error))
    for onset in onsets:
        at = monitor_times.get(onset)
        try:
            [(cue, _)] = numbered_av.beep_cues(samples, 2, onsets=[onset])
            beeps.append((cue, at))
        except AssertionError as error:
            if at is not None and (valid_intervals is None or contains(valid_intervals, at * 1_000_000)):
                errors.append(str(error))
    return dict(flash_cues=flashes, beep_cues=beeps, cue_errors=errors,
                **pair_live_cues(flashes, beeps, coverage, valid_intervals))


def require_monotonic_frame_numbers(numbers):
    # The capture path may sample a displayed frame twice. It cannot go back
    # to an older source frame during uninterrupted playback.
    if any(current < previous for previous, current in zip(numbers, numbers[1:])):
        raise ValueError('Decoded frame numbers go backwards.')


class RecordedVideo(NamedTuple):
    # Each decoded frame is aligned with its original integer PTS in timing.
    timing: dict
    frames: list[tuple[int | None, float, bool]]


class RecordingDecodeError(RuntimeError):
    """A logged picture decode could not finish."""


def decode_recording_pixels(path, log_path):
    command = ['ffmpeg', '-v', 'error', '-nostdin', '-i', str(path),
        '-map', '0:v:0', '-vf', mux_timing.MARKER_FILTER,
        '-fps_mode', 'passthrough', '-f', 'rawvideo', 'pipe:1']
    with log_path.open('xb') if log_path is not None else nullcontext() as log:
        try:
            pixels = subprocess.check_output(command, stderr=log, timeout=1800)
        except subprocess.TimeoutExpired as error:
            if log_path is None:
                raise
            raise RecordingDecodeError(f'Recording picture decode timed out; see {log_path}') from error
        except subprocess.CalledProcessError as error:
            if log_path is None:
                raise
            raise RecordingDecodeError(f'The recording picture decode did not complete; see {log_path}') from error
    if len(pixels) % 256 and log_path is not None:
        raise RecordingDecodeError(f'The recording picture decode did not complete; see {log_path}')
    assert len(pixels) % 256 == 0
    return pixels


def observe_recorded_video(path, *, require_numbered_flash=False, decode_log=None):
    timing = json.loads(subprocess.check_output(['ffprobe', '-v', 'error',
        '-select_streams', 'v:0', '-show_frames', '-show_entries',
        'stream=time_base:frame=pts,best_effort_timestamp_time', '-of', 'json', str(path)], timeout=1800))
    raw = decode_recording_pixels(path, decode_log)
    assert len(timing['frames']) == len(raw) // 256, 'decoded pixels/PTS count differs'
    decoded = []
    for index, frame in enumerate(timing['frames']):
        pixels = raw[index * 256:(index + 1) * 256]
        number = mux_timing.marker_id(pixels)
        flash = pixels[6 * 32 + 2] > 200 and (not require_numbered_flash or number is not None)
        decoded.append((number, float(frame['best_effort_timestamp_time']), flash))
    return RecordedVideo(timing, decoded)


def recording(root, allow_partial=False, *, require_numbered_flash=False, numbered_cues=False,
              monotonic_numbers=False, video=None):
    path = root / 'recording.mkv'
    if video is None:
        video = observe_recorded_video(path, require_numbered_flash=require_numbered_flash)
    timing, decoded = video
    moments = [(at, flash) for _, at, flash in decoded]
    numbers = [number for number, _, _ in decoded if number is not None]
    audio_timing = json.loads(subprocess.check_output(['ffprobe', '-v', 'error',
        '-select_streams', 'a:0', '-show_entries', 'stream=start_time',
        '-of', 'json', str(path)], timeout=30))
    audio_origin = float(audio_timing['streams'][0]['start_time'])
    if monotonic_numbers:
        require_monotonic_frame_numbers(numbers)
    audio_bytes = subprocess.check_output(['ffmpeg', '-v', 'error', '-nostdin',
        '-i', str(root / 'recording.mkv'), '-map', '0:a:0', '-f', 'f32le',
        '-ac', '2' if numbered_cues else '1', '-ar', '48000', 'pipe:1'], timeout=1800)
    audio = array('f'); audio.frombytes(audio_bytes)
    if numbered_cues:
        count = len(audio) // 2
        coverage = (audio_origin, audio_origin + count / 48000)
        onsets = pulse_samples(audio, channels=2)
        metrics = numbered_metrics(((n, flash, at) for n, at, flash in decoded), audio, onsets,
                                   lambda sample: audio_origin + sample / 48000, coverage)
        if allow_partial:
            # Ark grades its recorder integrity separately. Neither the old
            # proximity diagnostic nor the file's offsets grade live playback.
            flashes, _ = observed_flashes(moments, *coverage)
            return dict(decoded_frames=len(decoded), audio_frames=count,
                legacy=read_av_metric(pair, flashes, [audio_origin + sample / 48000 for sample in onsets]),
                **metrics)
        state = json.loads((root / 'result.json').read_text())
        supplied = rows(root / 'recorded.jsonl')
        encoder = json.loads(subprocess.check_output(['ffprobe', '-v', 'error', '-select_streams', 'v:0',
            '-show_entries', 'stream=time_base', '-of', 'json', str(root / 'video.mkv')], timeout=30))
        encoder_base = Fraction(encoder['streams'][0]['time_base'])
        mux_error = mux_timing.check_frames([number for number, _, _ in decoded], supplied, timing,
            encoder_base, state['video_base_us'], state['audio_admission_base_us'])
        assert len(decoded) == state['video_frames']
        assert audio_bytes == (root / 'audio.f32').read_bytes(), 'recording PCM is not byte-exact'
        assert count == state['source_audio_frames'] + state['timestamp_gap_frames']
        return dict(unique_frames=len(set(numbers)), decoded_frames=len(decoded), audio_frames=count,
            pcm_byte_exact=True, max_picture_pts_error_us=mux_error, audio_observation_seconds=coverage,
            legacy=read_av_metric(legacy_recording_metrics, supplied, decoded, onsets, count,
                state['audio_base_us'], encoder_base, Fraction(timing['streams'][0]['time_base'])),
            **metrics)
    beeps = [audio_origin + frame / 48000 for frame in pulse_samples(audio)]
    audio_end = audio_origin + len(audio) / 48000
    flashes, excluded = observed_flashes(moments, audio_origin, audio_end)
    return dict(unique_frames=len(set(numbers)), decoded_frames=len(decoded),
        audio_frames=len(audio), audio_observation_seconds=[audio_origin, audio_end],
        excluded_unobserved_flashes=excluded, av=pair(flashes, beeps, allow_partial=allow_partial))


def monitor_beeps(timing, onsets):
    if isinstance(timing, MonitorSamples):
        sample_timing = timing.sample_timing
    else:
        indices = [row['first_sample'] for row in timing]

        def sample_timing(sample):
            index = bisect.bisect_right(indices, sample) - 1
            assert index >= 0
            row = timing[index]
            offset = sample - row['first_sample']
            if row.get('timing_valid', True) and offset < row['frames']:
                return row['first_app_us'], offset

    for cue, sample in onsets:
        observation = sample_timing(sample)
        if observation is not None:
            at, offset = observation
            yield cue, (at + offset * 1000000 / 48000) / 1000000


def presentation(root, valid_intervals=None, *, numbered_cues=False, allow_partial=False, evidence=None):
    pictures = rows(root / 'presented.jsonl') if evidence is None else evidence.tables['presented-picture']
    identified = list(filter(has_picture_identity, pictures))
    state = (json.loads((root / 'result.json').read_text()) if evidence is None
             else evidence.one('player-result'))
    source_start = state['audio_base_us']
    source_end = source_start + state['audio_frames'] * 1000000 / 48000
    references, excluded = observed_flashes(
        [(v['reference_us'], v['flash']) for v in identified], source_start, source_end)
    selected = set(references)
    flashes = [v['app_us'] / 1000000 for i, v in enumerate(identified)
        if v['flash'] and (i == 0 or not identified[i-1]['flash']) and v['reference_us'] in selected]
    timing = rows(root / 'monitor.jsonl') if evidence is None else evidence.tables['monitor-sample']
    samples = array('f'); samples.frombytes((root / 'monitor.f32').read_bytes())
    onsets = pulse_samples(samples, channels=2)
    monitor_times = dict(monitor_beeps(timing, ((sample, sample) for sample in onsets)))
    beeps = list(monitor_times.values())
    receipt = dict(unique_frames=len({row['number'] for row in identified if row['numbered']}),
        ticks=len(pictures), source_audio_observation_us=[source_start, source_end],
        excluded_unobserved_flash_references_us=excluded)
    if not numbered_cues:
        return dict(receipt, av=pair(flashes, beeps, valid_intervals=valid_intervals))
    if evidence is None:
        valid = [row for row in timing if row.get('timing_valid', True) and row['frames']]
        coverage = (valid[0]['first_app_us'] / 1000000,
                    valid[-1]['first_app_us'] / 1000000 + valid[-1]['frames'] / 48000) if valid else (0, 0)
    else:
        coverage = timing.coverage()
    numbered_pictures = ((row['number'] if row['numbered'] else None, row['flash'], row['app_us'] / 1000000)
                         for row in identified)
    if allow_partial:
        return dict(receipt, monitor_observation_seconds=coverage,
                    **live_numbered_metrics(numbered_pictures, samples, onsets, monitor_times,
                                            coverage, valid_intervals))
    assert valid_intervals is None  # The CPU loop grades the entire measured window.
    assert coverage != (0, 0), 'no timed audio monitor samples'
    return dict(receipt, monitor_observation_seconds=coverage,
                legacy=read_av_metric(pair, flashes, beeps),
                **numbered_metrics(numbered_pictures, samples, onsets, monitor_times.get, coverage))


def input_latency(events, root, valid_intervals=None):
    pictures = rows(root / 'presented.jsonl')
    captures = sorted(e['capture_us'] for e in events if e['event'] == 'click-queued')
    transitions, previous = [], False
    for row in filter(has_picture_identity, pictures):
        if row['response'] != previous:
            transitions.append(row['app_us'])
        previous = row['response']
    latencies = []
    # The source-start click is not a response-toggle probe.
    transitions.sort()
    for start, end in zip(captures[1:], captures[2:] + [float('inf')]):
        first = bisect.bisect_left(transitions, start)
        if first < len(transitions) and transitions[first] < end:
            if valid_intervals is None or contains(valid_intervals, start, transitions[first]):
                latencies.append(transitions[first] - start)
    if valid_intervals is not None and not latencies:
        return None
    assert latencies, 'no app-presented input responses'
    latencies.sort()
    return dict(samples=len(latencies), p95_us=latencies[min(len(latencies) - 1, int(len(latencies) * .95))],
                max_us=max(latencies), values=latencies)
