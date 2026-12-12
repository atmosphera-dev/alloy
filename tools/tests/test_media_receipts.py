# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import json
from pathlib import Path
import struct
import tempfile
import unittest
import zlib

from guest_test_support.media.receipts import ReceiptError, ReceiptReader, capacity as receipt_capacity, validate


NAME = 'grading-receipts.bin'


def write_receipts(path, rows, *, capacity=None):
    """Build files independently of the reader's format constants."""
    capacity = capacity or len(rows)
    with path.open('wb') as output:
        output.truncate(64 + capacity * 1024)
        output.write(struct.pack('<8s7Q', b'ALYRCPT1', capacity, len(rows), len(rows), len(rows) + 1, 0, 0, 0))
        for i, row in enumerate(rows):
            output.seek(64 + i * 1024)
            payload = json.dumps(row).encode()
            output.write(struct.pack('<QII', i + 1, len(payload), zlib.adler32(payload)) + payload)


class ReceiptReaderTests(unittest.TestCase):
    pcm = {'event': 'pcm', 'sequence': 7, 'frames': 480}
    finished = {'event': 'finished'}

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.path = Path(directory.name) / NAME

    def replace_bytes(self, offset, data):
        with self.path.open('r+b', buffering=0) as output:
            output.seek(offset)
            output.write(data)

    def word(self, offset, value):
        self.replace_bytes(offset, struct.pack('<Q', value))

    def test_live_reader_follows_contiguous_commit_only(self):
        with ReceiptReader(self.path) as reader:
            self.assertEqual(reader.poll(), [])
            self.path.touch()
            self.assertEqual(reader.poll(), [])
            with self.path.open('r+b') as output:
                output.truncate(64 + 2 * 1024)
            self.assertEqual(reader.poll(), [])
            write_receipts(self.path, [self.pcm, self.finished])
            self.word(32, 0)  # All slots ready, but not yet committed.
            self.word(24, 0)
            self.assertEqual(reader.poll(), [])
            self.word(24, 1)
            self.assertEqual(reader.poll(), [self.pcm])
            self.assertEqual(reader.poll(), [])
            self.word(24, 2)
            self.assertEqual(reader.poll(), [self.finished])
            self.word(32, 3)
        self.assertEqual(validate(self.path).events, [self.pcm, self.finished])

    def test_wall_budget_leaves_room_for_short_pulse_fragments(self):
        # At 24 stereo frames per monitor receipt, the real null sink needs
        # 2,000 slots/s for monitor timing alone. Other receipts need headroom.
        self.assertGreater(receipt_capacity(3600) - receipt_capacity(0), 3600 * (48000 // 24 + 500))

    def test_final_validation_rechecks_live_rows(self):
        write_receipts(self.path, [self.pcm, self.finished])
        with ReceiptReader(self.path) as reader:
            self.assertEqual(reader.poll(), [self.pcm, self.finished])
        self.replace_bytes(80, b'[')
        with self.assertRaisesRegex(ReceiptError, 'checksum'):
            validate(self.path)

    def test_capacity_failure_is_visible_live_and_after_exit(self):
        write_receipts(self.path, [self.pcm])
        self.word(16, 2)
        self.word(32, 0)
        self.word(40, 1)
        with ReceiptReader(self.path) as reader:
            with self.assertRaisesRegex(ReceiptError, 'receipt capacity exhausted'):
                reader.poll()
        with self.assertRaisesRegex(ReceiptError, 'receipt capacity exhausted'):
            validate(self.path)

    def test_final_validation_requires_header_index_and_terminal_receipt(self):
        with self.assertRaisesRegex(ReceiptError, 'missing'):
            validate(self.path)
        for offset, value, message in ((0, 0, 'header'), (8, 3, 'length'), (16, 1, 'index'),
                                       (24, 3, 'index'), (32, 0, 'seal'), (32, 2, 'index'),
                                       (64, 0, 'publication'), (72, 1009, 'size')):
            with self.subTest(offset=offset, value=value):
                write_receipts(self.path, [self.pcm, self.finished])
                self.word(offset, value)
                with self.assertRaisesRegex(ReceiptError, message):
                    validate(self.path)
        write_receipts(self.path, [self.pcm])
        with self.assertRaisesRegex(ReceiptError, 'terminal'):
            validate(self.path)
        with self.path.open('r+b') as output:
            output.truncate(32)
        with self.assertRaisesRegex(ReceiptError, 'header'):
            validate(self.path)
