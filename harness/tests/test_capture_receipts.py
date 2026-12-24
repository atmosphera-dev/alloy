# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Final capture evidence requires one complete numeric terminal receipt."""
import importlib.util
from pathlib import Path
import tempfile
import unittest

spec = importlib.util.spec_from_file_location(
    'capture_receipts', Path(__file__).resolve().parents[1] / 'analysis/capture_receipts.py')
receipts = importlib.util.module_from_spec(spec)
spec.loader.exec_module(receipts)


def receipt(captured='2', received='4', dropped='0', packet='packets'):
    return (f'{captured} {packet} captured\n'
            f'{received} {packet} received by filter\n'
            f'{dropped} {packet} dropped by kernel\n')


class CaptureReceipts(unittest.TestCase):
    def test_complete_zero_receipt_and_unequal_filter_counts(self):
        counters = dict(captured=2, received_by_filter=4, dropped_by_kernel=0)
        self.assertEqual(receipts.parse_capture_receipt(receipt()), counters)
        self.assertEqual(receipts.validate_capture_receipt(receipt()),
                         dict(counters=counters, error=None))
        self.assertIsNone(receipts.validate_capture_receipt(receipt('0', '0'))['error'])

    def test_singular_packet_grammar(self):
        result = receipts.validate_capture_receipt(receipt('1', '1', packet='packet'))
        self.assertIsNone(result['error'])
        self.assertEqual(result['counters']['captured'], 1)

    def test_nonzero_drops_retain_numeric_evidence(self):
        for dropped in (1, 10, 20, 100):
            with self.subTest(dropped=dropped):
                result = receipts.validate_capture_receipt(receipt(dropped=str(dropped)))
                self.assertEqual(result['counters']['dropped_by_kernel'], dropped)
                self.assertEqual(result['error'], f'nonzero kernel drops: {dropped}')

    def test_absent_statistics(self):
        for text in (None, '', 'tcpdump: listening on eno1\n'):
            with self.subTest(text=text):
                result = receipts.validate_capture_receipt(text)
                self.assertIsNone(result['counters'])
                self.assertIn('missing', result['error'])

    def test_malformed_numeric_fields(self):
        for field in ('captured', 'received', 'dropped'):
            for value in ('-1', '1.5', 'bad', '+0', '1e2', '0x0', '\u0660', ''):
                with self.subTest(field=field, value=value):
                    result = receipts.validate_capture_receipt(receipt(**{field: value}))
                    self.assertIsNone(result['counters'])
                    self.assertIn('malformed', result['error'])

    def test_missing_fields(self):
        lines = receipt().splitlines(keepends=True)
        for index in range(3):
            with self.subTest(index=index):
                result = receipts.validate_capture_receipt(''.join(lines[:index] + lines[index + 1:]))
                self.assertIsNone(result['counters'])
                self.assertIn('incomplete', result['error'])

    def test_duplicate_same_and_conflicting_blocks(self):
        for second in (receipt(), receipt(dropped='10')):
            with self.subTest(second=second):
                result = receipts.validate_capture_receipt(receipt() + second)
                self.assertIsNone(result['counters'])
                self.assertIn('duplicate', result['error'])

    def test_partial_final_line_and_trailing_data(self):
        for text in (receipt().rstrip('\n'), receipt() + 'partial',
                     receipt() + 'tcpdump: trailing diagnostic\n', receipt() + '\n'):
            with self.subTest(text=text):
                result = receipts.validate_capture_receipt(text)
                self.assertIsNone(result['counters'])
                self.assertIsNotNone(result['error'])

    def test_startup_diagnostics_before_terminal_block(self):
        text = ('tcpdump: verbose output suppressed, use -v[v]... for full protocol decode\n'
                'tcpdump: packet printing suppressed\n'
                'listening on eno1, link-type EN10MB (Ethernet), snapshot length 262144 bytes\n'
                + receipt())
        self.assertIsNone(receipts.validate_capture_receipt(text)['error'])

    def test_whole_lines_and_coherent_order(self):
        lines = receipt().splitlines(keepends=True)
        for text in ('prefix ' + receipt(), receipt().replace('captured', 'captured suffix'),
                     ''.join(reversed(lines)), lines[0] + lines[0] + lines[2],
                     lines[0] + 'diagnostic\n' + ''.join(lines[1:]),
                     receipt(dropped='bad') + receipt()):
            with self.subTest(text=text):
                result = receipts.validate_capture_receipt(text)
                self.assertIsNone(result['counters'])
                self.assertIsNotNone(result['error'])

    def test_every_capture_log_reaches_the_gate(self):
        logs = ('uplink.log', 'nflog.log', 'observe/tcpdump.log', 'enforce/tcpdump.log')
        for bad in (None, *logs):
            for content in (receipt(dropped='10'), None):
                with self.subTest(bad=bad, content=content), tempfile.TemporaryDirectory() as root:
                    campaign = Path(root)
                    for name in logs:
                        path = campaign / name
                        path.parent.mkdir(exist_ok=True)
                        if name != bad:
                            path.write_text(receipt())
                        elif content is not None:
                            path.write_text(content)
                    collected, failures = receipts.collect_capture_receipts(
                        campaign, ('observe', 'enforce'))
                    self.assertEqual(tuple(collected), logs)
                    self.assertEqual([name for name in logs if collected[name]['error']],
                                     [bad] if bad else [])
                    self.assertEqual(len(failures), 1 if bad else 0)
                    if bad:
                        self.assertIn(str(campaign / bad), failures[0])
                        self.assertIn(collected[bad]['error'], failures[0])


if __name__ == '__main__':
    unittest.main()
