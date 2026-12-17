# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Follow the native writer's committed prefix, then independently validate it."""
from array import array
from bisect import bisect_right
import ctypes
from functools import cache
import json
import mmap
import os
import struct
import zlib


NAME = 'grading-receipts.bin'
HEADER = struct.Struct('<8s7Q')
PREFIX = struct.Struct('<QII')
RECORD_SIZE = 1024
MAGIC = b'ALYRCPT1'
MONITOR_ROUTE_KEYS = ('sink_input', 'sink_index', 'monitor_source_index')
FAILURES = {1: 'receipt capacity exhausted', 2: 'grading receipt exceeds record size',
            3: 'grading receipt commit index incomplete'}
# Bulk observations used after collection, not by live endpoint probes.
TABLES = frozenset(('presented-picture', 'recorded-picture', 'monitor-sample',
                    'audio-observation', 'pcm-submission', 'playback-shed', 'player-result',
                    'recorder-admission', 'monitor-route'))

DISPLAY = frozenset(('presentation-clock', 'output-mode', 'output-removed', 'surface-commit',
                     'presentation-feedback', 'frame-callback', 'presentation-discarded',
                     'feedback-pending', 'window-configure', 'window-end', 'display-error'))


def capacity(wall_seconds):
    # The private Pulse sink can deliver 24-frame fragments at 48 kHz:
    # about 2,000 monitor receipts/s even with the larger requested fragment.
    # Budget PCM, admissions, pictures, native feedback and burst headroom
    # above that, plus five minutes for startup and shutdown drain.
    return (max(0, int(wall_seconds) + 1) + 300) * 4096


class ReceiptError(RuntimeError):
    """No grade is possible from this file."""


@cache
def acquire_word():
    try:
        load = ctypes.CDLL('libatomic.so.1').__atomic_load_8
    except (OSError, AttributeError) as error:
        raise ReceiptError('Live grading receipts require libatomic.so.1.') from error
    load.argtypes = (ctypes.c_void_p, ctypes.c_int)
    load.restype = ctypes.c_uint64
    return load


def check_failure(failure):
    if failure:
        raise ReceiptError(FAILURES.get(failure, f'Unknown grading receipt failure {failure}.'))


def check_length(capacity, size):
    if not capacity or size != HEADER.size + capacity * RECORD_SIZE:
        raise ReceiptError('Grading receipt file length does not match its capacity.')


def decode(record, index):
    if len(record) != RECORD_SIZE:
        raise ReceiptError(f'Truncated grading receipt {index + 1}.')
    published, size, checksum = PREFIX.unpack_from(record)
    if published != index + 1:
        raise ReceiptError(f'Invalid grading receipt publication at slot {index + 1}.')
    if not 0 < size <= RECORD_SIZE - PREFIX.size:
        raise ReceiptError(f'Invalid grading receipt size at slot {index + 1}.')
    payload = record[PREFIX.size:PREFIX.size + size]
    if zlib.adler32(payload) != checksum:
        raise ReceiptError(f'Invalid grading receipt checksum at slot {index + 1}.')
    try:
        event = json.loads(payload)
    except (ValueError, UnicodeError) as error:
        raise ReceiptError(f'Invalid grading receipt JSON at slot {index + 1}.') from error
    if not isinstance(event, dict) or not isinstance(event.get('event'), str) or not event['event']:
        raise ReceiptError(f'Missing grading receipt type at slot {index + 1}.')
    return event


class ReceiptReader:
    def __init__(self, path):
        self.path = path
        self.mapping = None
        self.capacity = self.cursor = 0

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def close(self):
        if self.mapping is not None:
            self.mapping.close()
            self.mapping = None

    @staticmethod
    def load(mapping, offset):
        # ACCESS_COPY only to expose the address via ctypes. The reader never
        # stores to it. Acquire pairs with the C++ producer's release stores.
        address = ctypes.addressof(ctypes.c_char.from_buffer(mapping, offset))
        return acquire_word()(address, 2)  # __ATOMIC_ACQUIRE

    def open_if_ready(self):
        try:
            source = self.path.open('rb')
        except FileNotFoundError:
            return
        with source:
            size = os.fstat(source.fileno()).st_size
            if size < HEADER.size:  # open() raced the producer's preallocation.
                return
            mapping = mmap.mmap(source.fileno(), size, access=mmap.ACCESS_COPY)
        try:
            magic = self.load(mapping, 0)
            if not magic:
                return  # File allocated, but header not yet published.
            if magic != int.from_bytes(MAGIC, 'little'):
                raise ReceiptError('Unsupported grading receipt header.')
            self.capacity = struct.unpack_from('<Q', mapping, 8)[0]
            check_length(self.capacity, size)
            self.mapping = mapping
        finally:
            if self.mapping is None:
                mapping.close()

    def poll(self):
        try:
            if self.mapping is None:
                self.open_if_ready()
            if self.mapping is None:
                return []
            check_failure(self.load(self.mapping, 40))
            committed = self.load(self.mapping, 24)
            if not self.cursor <= committed <= self.capacity:
                raise ReceiptError('Inconsistent live grading receipt commit index.')
            events = []
            for index in range(self.cursor, committed):
                start = HEADER.size + index * RECORD_SIZE
                event = decode(self.mapping[start:start + RECORD_SIZE], index)
                if event['event'] not in TABLES:
                    events.append(event)
            self.cursor = committed
            return events
        except OSError as error:
            raise ReceiptError(f'Cannot read live grading receipts: {error}') from error


def extend_range(bounds, value):
    low, high = bounds
    bounds[0] = value if low is None else min(low, value)
    bounds[1] = value if high is None else max(high, value)


class MonitorSamples:
    """Keep grading totals and a fixed-width index into captured stereo PCM."""
    def __init__(self):
        self._ends = array('Q')
        self._app_us = array('q')
        self._valid = bytearray()
        self._route = None
        self._single_route = True
        self._chunks = self._frames = self._invalid = self._missing = 0
        self._latency = [None, None]
        self._sink = [None, None]
        self._first_timed = self._last_timed = None

    def __len__(self):
        return self._chunks

    def append(self, row):
        first, frames = row.get('first_sample'), row.get('frames')
        if (type(first) is not int or first != self._frames or type(frames) is not int
                or not 0 <= frames < (1 << 64) - self._frames):
            raise ReceiptError('Monitor timing grading receipts have an incomplete sample range.')
        route = tuple(row.get(key) for key in MONITOR_ROUTE_KEYS)
        if any(type(index) is not int for index in route):
            raise ReceiptError('Invalid route in monitor-sample grading receipt.')
        if self._route is None:
            self._route = route
        self._single_route &= self._route == route

        valid = row.get('timing_valid', True)
        missing = row.get('missing_frames', 0)
        if type(valid) is not bool:
            raise ReceiptError('Invalid timing_valid in monitor-sample grading receipt.')
        if type(missing) is not int or missing < 0:
            raise ReceiptError('Invalid missing_frames in monitor-sample grading receipt.')
        at = 0
        if valid:
            latency, sink = row.get('latency_us'), row.get('sink_us')
            if type(latency) is not int:
                raise ReceiptError('Invalid latency_us in monitor-sample grading receipt.')
            if type(sink) is not int:
                raise ReceiptError('Invalid sink_us in monitor-sample grading receipt.')
            extend_range(self._latency, latency)
            extend_range(self._sink, sink)
            if frames:
                at = row.get('first_app_us')
                if type(at) is not int or not -(1 << 63) <= at < (1 << 63):
                    raise ReceiptError('Invalid first_app_us in monitor-sample grading receipt.')
                if self._first_timed is None:
                    self._first_timed = at
                self._last_timed = (at, frames)
        else:
            self._invalid += 1

        self._chunks += 1
        self._frames += frames
        self._missing += missing
        # Empty rows contribute totals but cover no sample. All other rows
        # need just an end index, signed timestamp and validity byte.
        if frames:
            self._ends.append(self._frames)
            self._app_us.append(at)
            self._valid.append(valid)

    def check_pcm_size(self, path):
        if not self._chunks or self._frames * 8 != path.stat().st_size:
            raise ReceiptError('Monitor timing grading receipts do not account for the captured PCM.')

    def matches_route(self, route):
        return self._single_route and self._route == tuple(route[key] for key in MONITOR_ROUTE_KEYS)

    def measurement(self):
        return dict(invalid_timing_chunks=self._invalid, missing_monitor_frames=self._missing,
                    reported_latency_us=dict(zip(('min', 'max'), self._latency)),
                    sink_latency_us=dict(zip(('min', 'max'), self._sink)),
                    chunks=self._chunks, frames=self._frames)

    def coverage(self):
        if self._last_timed is None:
            return (0, 0)
        at, frames = self._last_timed
        return (self._first_timed / 1000000, at / 1000000 + frames / 48000)

    def sample_timing(self, sample):
        assert self._chunks and sample >= 0
        index = bisect_right(self._ends, sample)
        if index == len(self._ends) or not self._valid[index]:
            return None
        first = self._ends[index - 1] if index else 0
        return self._app_us[index], sample - first


class ValidatedReceipts:
    """Events and bulk tables from one seal-checked file, not from stdout."""
    def __init__(self):
        self.events = []
        self.tables = {name: [] for name in TABLES}
        self.tables['monitor-sample'] = MonitorSamples()

    def append(self, event):
        table = self.tables.get(event['event'])
        (self.events if table is None else table).append(event)

    def one(self, kind):
        rows = self.tables[kind]
        if len(rows) != 1:
            raise ReceiptError(f'Expected one {kind} grading receipt; found {len(rows)}.')
        return rows[0]


def validate(path):
    # Only called after shutdown. Buffered reads avoid mapping a truncated file
    # and check every committed slot again, even those consumed live.
    try:
        with path.open('rb') as source:
            header = source.read(HEADER.size)
            if len(header) != HEADER.size:
                raise ReceiptError('Truncated grading receipt header.')
            magic, capacity, reserved, committed, sealed, failure, zero1, zero2 = HEADER.unpack(header)
            if magic != MAGIC or zero1 or zero2:
                raise ReceiptError('Unsupported grading receipt header.')
            check_failure(failure)
            check_length(capacity, os.fstat(source.fileno()).st_size)
            if not sealed:
                raise ReceiptError('Grading receipts were not sealed at shutdown.')
            if not 0 < committed <= capacity or reserved != committed or sealed != committed + 1:
                raise ReceiptError('Inconsistent final grading receipt commit index.')
            result = ValidatedReceipts()
            for index in range(committed):
                event = decode(source.read(RECORD_SIZE), index)
                if (event['event'] == 'finished') != (index + 1 == committed):
                    raise ReceiptError('Missing or misplaced terminal grading receipt.')
                result.append(event)
            return result
    except FileNotFoundError as error:
        raise ReceiptError('Grading receipts are missing.') from error
    except OSError as error:
        raise ReceiptError(f'Cannot read final grading receipts: {error}') from error
