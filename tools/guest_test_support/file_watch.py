# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Counts how often anybody opens a file, for tests that must not depend on time."""
import ctypes
from contextlib import contextmanager, suppress
import os
import struct


@contextmanager
def times_opened(path):
    """Yields how often somebody has opened the file since then, told by the kernel."""
    system = ctypes.CDLL(None, use_errno=True)
    events = system.inotify_init1(os.O_NONBLOCK | os.O_CLOEXEC)
    access, close, opened = 0x1, 0x10, 0x20  # Equal events in a row become one, so what comes between is told, too.
    assert events >= 0 and system.inotify_add_watch(events, os.fsencode(path), access | close | opened) >= 0
    seen = []

    def count():
        with suppress(BlockingIOError):
            while True:  # A watch of one file has no names in its events.
                seen.extend(mask for _, mask, _, _ in struct.iter_unpack('iIII', os.read(events, 4096)))
        return seen.count(opened)
    try:
        yield count
    finally:
        os.close(events)
