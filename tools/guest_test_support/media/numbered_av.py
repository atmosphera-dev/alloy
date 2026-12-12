# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Waveform and picture cue identity, independent of all observation clocks."""
import math
import statistics

RATE = 48_000
FRAMES_PER_CUE = 120
FIRST_CUE_FRAME = 30
TAG_DIGITS = 3
TAG_RADIX = 16
MAX_CUES = TAG_RADIX ** TAG_DIGITS
PREAMBLE_START_SECONDS = 0.35


def cue_frequencies(cue):
    assert 0 <= cue < MAX_CUES, cue
    return [tag_frequency(place, cue // (TAG_RADIX ** place) % TAG_RADIX)
            for place in range(TAG_DIGITS)]


def tag_frequency(place, value):
    return 2000 + (18 * place + value) * 125


def ffmpeg_tags():
    # Three quiet FSK symbols precede the onset. Their combined peak is below
    # the beep detector threshold even if all three sinusoids align.
    t = f'(t-{PREAMBLE_START_SECONDS})'
    tones = '+'.join(f'0.026*sin(2*PI*({tag_frequency(place, 0)}+'
                     f'125*mod(floor({t}/{2 * TAG_RADIX ** place})\\,{TAG_RADIX}))*t)'
                     for place in range(TAG_DIGITS))
    return f'if(gte({t}\\,0)*lt(mod({t}\\,2)\\,0.145)\\,{tones}\\,0)'


def tone_power(samples, frequency):
    factor = 2 * math.cos(2 * math.pi * frequency / RATE)
    prev, older = 0, 0
    for sample in samples:
        prev, older = sample + factor * prev - older, prev
    return prev * prev + older * older - factor * prev * older


def decode_cue(samples):
    cue = 0
    for place in range(TAG_DIGITS):
        (second, _), (best, digit) = sorted((tone_power(samples, tag_frequency(place, value)), value)
                                             for value in range(TAG_RADIX))[-2:]
        if best < (len(samples) * .003) ** 2 or best < 4 * second:
            return None
        cue += digit * TAG_RADIX ** place
    return cue


def beep_cues(samples, channels, *, onsets=None):
    if onsets is None:
        # Retain the legacy onset trigger so the identity payload never supplies
        # an alternate timestamp or changes the grouping rule.
        from .analyze import pulse_samples
        onsets = pulse_samples(samples, channels=channels)
    cues = []
    for first in onsets:
        # Independently read three 24-ms preamble windows. Corruption can
        # invalidate a window, but a conflicting or unreadable ID fails the
        # whole observation, even at EOF and during warmup.
        identities = set()
        for lag in (20, 50, 80):
            start = first - (lag + 24) * (RATE // 1000)
            stop = first - lag * (RATE // 1000)
            if start >= 0:
                identity = decode_cue(samples[start * channels:stop * channels:channels])
                if identity is not None:
                    identities.add(identity)
        assert len(identities) == 1, f'undecodable beep onset at sample {first}: IDs {sorted(identities)}'
        cues.append((identities.pop(), first))
    return cues


def flash_cues(pictures):
    cues = {}
    for number, flash, at in pictures:
        if flash:
            assert number is not None, ('undecodable flash', at)
            frame = number - FIRST_CUE_FRAME
            assert frame >= 0 and frame % FRAMES_PER_CUE < 2, ('invalid flash ID', number, at)
            cues.setdefault(frame // FRAMES_PER_CUE, at)
    return list(cues.items())


def pair_cues(flashes, beeps, coverage, warmup=5):
    assert flashes and beeps, 'no identified flash/beep observations'
    audio = dict(beeps)
    assert len(audio) == len(beeps), ('repeated beep ID', beeps)
    start, end = coverage
    assert start < end
    origin = max(flashes[0][1], beeps[0][1])
    offsets, excluded = [], []
    for cue, flash in flashes:
        # A machine might show its last valid picture after audio ends. Still
        # measure it if the matching beep was actually observed.
        if cue not in audio and not start <= flash < end:
            excluded.append((cue, flash))
        elif flash >= origin + warmup:
            assert cue in audio, ('unpaired flash ID', cue, flash)
            offsets.append((cue, flash, (flash - audio[cue]) * 1_000_000))
    assert len(offsets) >= 3, offsets
    cue_ids = [cue for cue, _, _ in offsets]
    assert cue_ids == list(range(cue_ids[0], cue_ids[-1] + 1)), ('missing or out-of-order cue IDs', cue_ids)
    return dict(cue_statistics(offsets), excluded_unobserved=excluded)


def cue_statistics(offsets):
    width = min(10, max(1, len(offsets) // 4))
    first = statistics.median(value for _, _, value in offsets[:width])
    last = statistics.median(value for _, _, value in offsets[-width:])
    return dict(pairs=len(offsets), max_abs_offset_us=max(abs(v) for _, _, v in offsets),
                first_offset_us=first, last_offset_us=last, drift_change_us=last - first,
                observed_span_seconds=offsets[-1][1] - offsets[0][1],
                offsets=[(at, value) for _, at, value in offsets],
                 cue_ids=[cue for cue, _, _ in offsets])
