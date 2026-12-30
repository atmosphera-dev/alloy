# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""The relabeler finds every source file, and reads files and tables once."""
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location(
    'netlog_relabel', Path(__file__).resolve().parents[1] / 'analysis/netlog_relabel.py')
relabel = importlib.util.module_from_spec(spec)
spec.loader.exec_module(relabel)

DEFINITION = 'DefineNetworkTrafficAnnotation("{}", R"(semantics {{ sender: "x" }})");\n'


class CountedTable(dict):
    walks = 0

    def items(self):
        self.walks += 1
        return super().items()


class Relabeler(unittest.TestCase):
    def test_names_end_at_a_zero_byte_only(self):
        self.assertEqual(relabel.listed_paths(b'./b.cc\0./a\nb.cc\0./b.cc\0'), ['./a\nb.cc', './b.cc'])
        self.assertEqual(relabel.listed_paths(b''), [])
        self.assertEqual(os.fsencode(relabel.listed_paths(b'./\xff.cc\0')[0]), b'./\xff.cc')

    def test_line_numbers_are_those_of_a_count_from_the_start(self):
        for text in ('', 'a', '\n', 'a\nbc\n\n\nd', '\n\nx\r\ny'):
            ends = relabel.line_ends(text)
            for position in range(len(text) + 1):
                with self.subTest(text=text, position=position):
                    self.assertEqual(relabel.line_number(ends, position), text.count('\n', 0, position) + 1)

    def test_the_first_name_of_an_event_type_wins(self):
        self.assertEqual(relabel.event_names({'logEventTypes': {'A': 1, 'B': 2, 'C': 1}}), {1: 'A', 2: 'B'})
        self.assertEqual(relabel.event_names({}), {})
        data = relabel.blank()
        for kind in (2, 7):
            relabel.record(data, dict(type=kind, time='1', phase=0, params={}), {1: 'A', 2: 'B'})
        self.assertEqual(data['event_types'], {'B': 1, '7': 1})

    def test_a_run_reads_the_table_of_a_snapshot_once(self):
        with tempfile.TemporaryDirectory() as scratch:
            parts = Path(scratch) / 'run-1/netlog-parts-after-stop'
            parts.mkdir(parents=True)
            (parts / 'provenance.json').write_text('{}')
            (parts / 'event_file_0.json').write_text(''.join(
                f'{{"source":{{"id":{i}}},"type":2,"time":"{i}","phase":1,"params":{{"traffic_annotation":5}}}},\n'
                for i in range(20)))
            table = CountedTable(A=1, B=2)
            with patch.object(relabel, 'load_constants', return_value=dict(logEventTypes=table)):
                run = relabel.process_run(parts.parent, [parts / 'event_file_0.json'], {})
        self.assertEqual(run['annotations']['5']['event_types'], {'B': 20})
        self.assertEqual(table.walks, 1)

    def catalog(self, files):
        with tempfile.TemporaryDirectory() as scratch:
            source = Path(scratch) / 'src'
            summary = source / 'tools/traffic_annotation/summary'
            summary.mkdir(parents=True)
            (summary / 'annotations.xml').write_text('<annotations>' + ''.join(
                f'<item id="known_{i}"/>' for i in range(600)) + '</annotations>')
            for name, text in files.items():
                (source / name).write_text(text)
            return relabel.build_catalog(source)

    @unittest.skipUnless(shutil.which('rg'), 'needs rg')
    def test_the_lines_of_a_file_are_counted_once_for_all_its_annotations(self):
        class CountedText(str):
            scanned = 0

            def count(self, *args):
                CountedText.scanned += len(self)
                return super().count(*args)

        read = Path.read_text
        with patch.object(Path, 'read_text', lambda path, **kwargs: CountedText(read(path, **kwargs))), \
                patch.object(relabel, 'line_ends', wraps=relabel.line_ends, create=True) as ends:
            records, _, _ = self.catalog({'many.cc': ''.join(DEFINITION.format(f'many_{i}') for i in range(50))})
        self.assertEqual([records[f'many_{i}']['definitions'][0]['line'] for i in range(50)], list(range(1, 51)))
        self.assertEqual((CountedText.scanned, ends.call_count), (0, 1))

    @unittest.skipUnless(shutil.which('rg'), 'needs rg')
    def test_a_file_whose_name_has_a_newline_is_read_and_no_other(self):
        # The halves of that name are files too, and nothing lists them.
        records, _, info = self.catalog({
            'a\nb.cc': '\n\n' + DEFINITION.format('inside') + '\n' + DEFINITION.format('second'),
            'b.cc': 'no definition'})
        self.assertEqual(info['source_files_scanned'], 1)
        self.assertEqual([(d['file'], d['line']) for name in ('inside', 'second') for d in records[name]['definitions']],
                         [('a\nb.cc', 3), ('a\nb.cc', 5)])


if __name__ == '__main__':
    unittest.main()
