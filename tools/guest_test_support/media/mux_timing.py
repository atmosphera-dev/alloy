# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Verify the reference recorder's encoder and stream-copy timestamp rescaling."""
from fractions import Fraction

# Decode only the fixture's top-left marker grid in source-relative
# coordinates. The recorder keeps the entire native-size picture unchanged.
MARKER_FILTER = ('crop=ceil(iw*256/1920):ceil(ih*64/1080):0:0:exact=1,'
                 'scale=32:8:flags=neighbor,format=gray')


def rescale(ticks, source, destination):
    """FFmpeg av_rescale_q: nearest tick, half ties away from zero."""
    value = ticks * source / destination
    magnitude = abs(value)
    rounded = (2 * magnitude.numerator + magnitude.denominator) // (2 * magnitude.denominator)
    return -rounded if value < 0 else rounded


def file_time_us(pts_us, previous_us):
    """The recorder's RecordingFileTime(): the nearest millisecond, at least one after the last picture."""
    nearest = (pts_us + 500) // 1000 * 1000
    return nearest if previous_us is None else max(nearest, previous_us + 1000)


def check_frames(ids, supplied, timing, encoder_base, video_base_us, audio_base_us):
    """Join decoded IDs, ordered source receipts and integer mux PTS by frame index."""
    mux_base = Fraction(timing['streams'][0]['time_base'])
    encoder_base = Fraction(encoder_base)
    microsecond = Fraction(1, 1_000_000)
    offset = video_base_us - min(video_base_us, audio_base_us)
    # The recorder puts the microsecond source PTS on video.mkv's milliseconds;
    # the stream-copy input separately rounds -itsoffset into that input's time
    # base before muxing.
    input_offset = rescale(offset, microsecond, encoder_base)
    frames = timing['frames']
    if not ids or len(ids) != len(supplied) or len(ids) != len(frames):
        raise ValueError('Recording picture count changed during encoding/muxing.')
    previous = -1
    file_time = None
    max_error = Fraction(0)
    for index, (picture_id, row, frame) in enumerate(zip(ids, supplied, frames)):
        relative = row['ready_app_us'] - video_base_us
        if (row['index'] != index or row['pts_us'] != relative or
                relative <= previous or picture_id != (row['number'] if row['numbered'] else None)):
            raise ValueError(f'Recording source picture identity/order changed at frame {index}.')
        previous = relative
        file_time = file_time_us(relative, file_time)
        encoded = rescale(file_time, microsecond, encoder_base)
        expected = rescale(encoded + input_offset, encoder_base, mux_base)
        pts = int(frame['pts'])
        if pts != expected:
            raise ValueError(f'Recording frame {index} PTS {pts} != {expected} ticks at {mux_base}.')
        max_error = max(max_error, abs(pts * mux_base / microsecond - (relative + offset)))
    return float(max_error)


def marker_id(pixels):
    """Decode the source's 24-bit numbered marker, preserving unnumbered positions."""
    if len(pixels) != 256:
        raise ValueError('Incomplete decoded recording frame.')
    marker = sum(int(pixels[i] > 127) << i for i in range(32))
    return marker & 0xffffff if marker >> 24 == 0xa5 else None
