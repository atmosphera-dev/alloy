# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import os
from pathlib import Path
import socket
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch
from urllib.error import HTTPError
from urllib.request import Request, urlopen
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from guest_test_support import sdk_compile
import regular_devtools_probe as probe


def png(rows, width, color=2):
    """A PNG of already filtered rows, each with its filter number in front."""
    def chunk(kind, body):
        return struct.pack('>I', len(body)) + kind + body + struct.pack('>I', zlib.crc32(kind + body))
    header = struct.pack('>IIBBBBB', width, len(rows), 8, color, 0, 0, 0)
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', header) +
            chunk(b'IDAT', zlib.compress(b''.join(map(bytes, rows)))) + chunk(b'IEND', b''))


class FakeApp:
    """Answers each command with the given messages."""
    def __init__(self, *messages):
        self.events, self.sent, self.messages = [], [], messages

    def send(self, verb, view, **fields):
        self.sent.append((verb, view, probe.json.loads(fields['message'])))

    def wait(self, event, name, matches, after=0):
        self.events += [dict(event='cdp', name='view', message=probe.json.dumps(message))
                        for message in self.messages]
        return next(row for row in self.events[after:] if (row['event'], row['name']) == (event, name)
                    and matches(row))


class RegularDevToolsProbe(unittest.TestCase):
    def test_a_command_gets_the_answer_with_its_number(self):
        app = FakeApp(dict(method='Page.loadEventFired', params={}), dict(id=7, result=dict(of='another')),
                      dict(id=1, result=dict(of='this')))
        self.assertEqual(probe.Inspector(app, 'view').call('Page.enable', some=1), dict(of='this'))
        self.assertEqual(app.sent, [('cdp', 'view', dict(id=1, method='Page.enable', params=dict(some=1)))])
        with self.assertRaises(AssertionError):
            probe.Inspector(FakeApp(dict(id=1, error=dict(code=-32000))), 'view').call('Page.enable')

    def test_a_tree_keeps_shadow_roots_attributes_and_text(self):
        def node(kind, name, **fields):
            return dict(nodeType=kind, nodeName=name.upper(), localName=name if kind == 1 else '',
                        nodeValue='', **fields)
        text = dict(node(3, '#text'), nodeValue='words')
        host = node(1, 'div', attributes=['id', 'host', 'class', 'a b'], children=[text],
                    shadowRoots=[node(11, '#document-fragment', children=[node(1, 'i')])])
        self.assertEqual(probe.tree_shape(host), [
            'div', [['id', 'host'], ['class', 'a b']],
            [['#DOCUMENT-FRAGMENT', [], [], [['i', [], [], []]]]], [['#TEXT', 'words']]])

    def test_a_node_is_found_by_its_id_attribute(self):
        leaf = dict(nodeId=3, attributes=['class', 'main', 'id', 'leaf'])
        root = dict(nodeId=1, children=[dict(nodeId=2, attributes=['class', 'leaf'], children=[leaf])])
        self.assertEqual(probe.node_with_id(root, 'leaf'), 3)
        self.assertIsNone(probe.node_with_id(root, 'main'))

    def test_a_pixel_is_read_through_every_filter(self):
        rows = [[0, 1, 2, 3, 4, 5, 6], [1, 9, 9, 9, 1, 1, 1], [2, 1, 1, 1, 250, 0, 0],
                [3, 5, 5, 5, 10, 10, 10], [4, 1, 1, 1, 2, 2, 2]]
        pixels = [[[1, 2, 3], [4, 5, 6]], [[9, 9, 9], [10, 10, 10]], [[10, 10, 10], [4, 10, 10]],
                  [[10, 10, 10], [17, 20, 20]], [[11, 11, 11], [19, 22, 22]]]
        for y, row in enumerate(pixels):
            for x, expected in enumerate(row):
                self.assertEqual(probe.png_pixel(png(rows, 2), x, y), expected, (x, y))
        self.assertEqual(probe.png_pixel(png([[0, 7, 8, 9, 255]], 1, color=6), 0, 0), [7, 8, 9])
        with self.assertRaises(AssertionError):
            probe.png_pixel(png(rows, 2), 2, 0)

    def test_a_quad_is_compared_by_its_outer_edges(self):
        self.assertEqual(probe.bounds([5, 0, 10, 5, 5, 10, 0, 5]), [0, 0, 10, 10])
        self.assertTrue(probe.close_to([1, 2], [1 + 1 / 64, 2]))
        self.assertFalse(probe.close_to([1, 2], [1.02, 2]))
        self.assertFalse(probe.close_to([1, 2], [1, 2, 3]))

    def test_a_session_attaches_once_and_ends_last(self):
        def rows(*kinds):
            return [dict(event=kind, name='view') for kind in kinds] + [dict(event='cdp', name='other')]
        self.assertEqual(probe.session_of(rows('attached', 'cdp', 'cdp'), 'view'), dict(messages=2, ended=False))
        self.assertEqual(probe.session_of(rows('attached', 'cdp', 'detached'), 'view'), dict(messages=1, ended=True))
        for kinds in ((), ('cdp',), ('attached', 'detached', 'cdp'), ('attached', 'detached', 'detached'),
                      ('attached', 'detached', 'attached'), ('attached', 'attached', 'cdp')):
            with self.subTest(kinds=kinds), self.assertRaises(AssertionError):
                probe.session_of(rows(*kinds), 'view')

    def test_a_listening_socket_is_found_in_its_process(self):
        self.assertIn(os.getpid(), probe.process_tree(os.getppid()))
        for family, address in ((socket.AF_INET, '127.0.0.1'), (socket.AF_INET6, '::1')):
            with self.subTest(family=family), socket.socket(family) as listener:
                listener.bind((address, 0))
                self.assertEqual(probe.listeners([os.getpid()], prefix=()), {str(os.getpid()): []})
                listener.listen()
                self.assertEqual(len(probe.listeners([os.getpid()], prefix=())[str(os.getpid())]), 1)

    def test_sockets_only_count_when_every_process_was_looked_at(self):
        with patch.object(probe, 'process_tree', return_value=[1, 2]):
            self.assertEqual(probe.listeners_of_tree(1, lambda pids: {'1': [], '2': []}), {'1': [], '2': []})
            answers = iter([{'1': []}, {'1': [], '2': ['socket']}])  # The second process was missed at first.
            self.assertEqual(probe.listeners_of_tree(1, lambda pids: next(answers)), {'1': [], '2': ['socket']})
            with self.assertRaisesRegex(AssertionError, 'never stood still'):
                probe.listeners_of_tree(1, lambda pids: {'1': []})
        # A process that started while the others were looked at.
        trees = iter([[1], [1, 2], [1, 2], [1, 2]])
        with patch.object(probe, 'process_tree', lambda root: next(trees)):
            self.assertEqual(probe.listeners_of_tree(1, lambda pids: {str(pid): [] for pid in pids}),
                             {'1': [], '2': []})

    def test_a_socket_seen_once_is_kept(self):
        # Closed before the tree stood still, held by a process that ended, and joined by a second one.
        for looks, trees, expected in (
                ([{'1': ['a']}, {'1': [], '2': []}], [[1, 2]] * 4, {'1': ['a'], '2': []}),
                ([{'1': [], '2': ['a']}, {'1': []}], [[1, 2], [1], [1], [1]], {'1': [], '2': ['a']}),
                ([{'1': ['b']}, {'1': ['a'], '2': []}], [[1, 2]] * 4, {'1': ['a', 'b'], '2': []})):
            answers, states = iter(looks), iter(trees)
            with self.subTest(looks=looks), patch.object(probe, 'process_tree', lambda root: next(states)):
                self.assertEqual(probe.listeners_of_tree(1, lambda pids: next(answers)), expected)

    def test_a_case_needs_a_good_end_of_its_app(self):
        class Crashed(FakeApp):
            def seen(self, *_event):
                return []

            def quit(self):
                raise AssertionError('exit code -11')
        case = probe.Case.__new__(probe.Case)
        case.app = Crashed()
        with self.assertRaises(AssertionError):
            case.finish()
        case.app.seen = lambda *event: [dict(event=event[0])]  # quit() has checked the exit code already.
        case.finish()

    def test_a_vanished_path_belongs_to_nobody(self):
        self.assertFalse(probe.belongs_to(Path('/nonexistent/path'), os.getuid()))
        self.assertTrue(probe.belongs_to(Path('/'), Path('/').stat().st_uid))

    def test_traces_are_found_in_names_and_in_both_encodings(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            for name, content in (('plain', b'x secret y'), ('wide', 'a secret'.encode('utf-16-le')),
                                  ('clean', b's e c r e t'), ('a secret name', b'')):
                (root / name).write_bytes(content)
            (root / 'secret folder').mkdir()
            found, looked = probe.traces([root, root / 'missing'], ['secret'], os.getuid())
            self.assertEqual({Path(path).name for path in found},
                             {'plain', 'wide', 'a secret name', 'secret folder'})
            self.assertEqual(looked, 5)
            self.assertEqual(probe.traces([root], ['secret'], os.getuid() + 1), ([], 0))

    def test_the_fixture_serves_pages_and_named_answers(self):
        with probe.site_server({'/answer': 'words'}) as port:
            base = f'http://127.0.0.1:{port}'
            with urlopen(base + '/page?ticking') as page:
                self.assertIn(b'<title>inspected</title>', page.read())
            with urlopen(Request(base + '/answer?query', data=b'posted')) as answer:
                self.assertEqual(answer.read(), b'words')
            with self.assertRaises(HTTPError) as missing:
                urlopen(base + '/nothing')
            missing.exception.close()

    def test_every_situation_runs_in_each_mode_that_has_it(self):
        self.assertEqual({name for name, (_, modes) in probe.CASES.items() if modes != probe.MODES},
                         {'lock', 'record-deletion'})
        self.assertEqual(probe.MODES, ('stateless', 'memory', 'encrypted'))


class SdkCompileTest(unittest.TestCase):
    def test_a_failed_sdk_build_names_its_log(self):
        with tempfile.TemporaryDirectory() as folder, \
             patch.object(sdk_compile.subprocess, 'run') as run:
            evidence = Path(folder)
            run.return_value.returncode = 0
            sdk_compile.compile_with_sdk(Path('/s/app.cc'), Path('/sdk/lib/app'), Path('/sdk'), evidence)
            project = (evidence / 'project/CMakeLists.txt').read_text()
            for part in ('add_subdirectory("/sdk" alloy-sdk)', 'add_executable(app "/s/app.cc")', '"/sdk/lib"'):
                self.assertIn(part, project)
        with tempfile.TemporaryDirectory() as folder, \
             patch.object(sdk_compile.subprocess, 'run') as run:
            run.return_value.returncode = 2
            with self.assertRaisesRegex(RuntimeError, 'app.cc build exited 2; see .*build.log'):
                sdk_compile.compile_with_sdk(Path('/s/app.cc'), Path('/sdk/lib/app'), Path('/sdk'), Path(folder))


if __name__ == '__main__':
    unittest.main()
