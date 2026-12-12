# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Follow the native writer's committed prefix, then independently validate it."""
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


class ValidatedReceipts:
    """Events and bulk tables from one seal-checked file, not from stdout."""
    def __init__(self):
        self.events = []
        self.tables = {name: [] for name in TABLES}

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
