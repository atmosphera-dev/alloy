#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Unit tests for trace_coverage (Note (8)): a trace counts only when it
covers the whole run."""
from contextlib import contextmanager, suppress
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import trace_coverage as tc

LISTEN = ('/usr/bin/strace: ptrace(PTRACE_LISTEN,pid:1256828,sig:0): '
          'Input/output error')
CHILD_TIMEOUT = 30


@contextmanager
def child_with_stdin(command, **kwargs):
    child = subprocess.Popen(command, stdin=subprocess.PIPE, **kwargs)
    try:
        yield child
    finally:
        try:
            with suppress(BrokenPipeError):
                child.stdin.close()
        finally:
            try:
                child.wait(timeout=CHILD_TIMEOUT)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait(timeout=CHILD_TIMEOUT)


class TraceFolder:
    def __init__(self, root, prefix='trace'):
        self.root, self.prefix = Path(root), prefix

    def add(self, pid, *rows):
        (self.root / f'{self.prefix}.{pid}').write_text(''.join(r + '\n' for r in rows))


class TraceCompleteTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.folder = TraceFolder(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def problems(self, log='', root=100, prefix='trace'):
        return tc.trace_problems(Path(self.tmp.name), prefix, log, root)

    def complete(self):
        self.folder.add(100, '1.0 execve("/app", ["app"], 0x1 /* 3 vars */) = 0',
                        '2.0 exit_group(0)                  = ?',
                        '2.1 +++ exited with 0 +++')
        self.folder.add(101, '1.5 write(1, "x", 1) = 1', '2.0 +++ exited with 0 +++')
        self.folder.add(102, '1.6 kill(77, SIGTERM) = 0', '1.7 +++ killed by SIGTERM +++')
        self.folder.add(103, '1.8 +++ killed by SIGKILL (core dumped) +++')
        self.folder.add(104, '1.9 +++ superseded by execve in pid 105 +++')
        self.folder.add(105, '2.0 +++ exited with 241 +++')

    def test_complete_trace_has_no_problems(self):
        self.complete()
        self.assertEqual(self.problems(log='[1:2:INFO] chrome says strace: nothing\n'), [])

    def test_superseded_trace_requires_successor(self):
        self.complete()
        successor = self.folder.root / 'trace.105'
        successor.unlink()
        self.assertIn(successor.name, ' '.join(self.problems()))
        self.folder.add(105, '2.0 write(1, "x", 1) = 1')
        self.assertIn(successor.name, ' '.join(self.problems()))

    def test_without_timestamps(self):
        self.folder.add(100, 'exit_group(0) = ?', '+++ exited with 0 +++')
        self.assertEqual(self.problems(), [])

    def test_regular_prefix(self):
        folder = TraceFolder(self.tmp.name, 'syscalls')
        folder.add(7, '1.0 +++ exited with 0 +++')
        self.assertEqual(self.problems(root=7, prefix='syscalls'), [])

    def test_no_traces(self):
        self.assertIn('no trace files', ' '.join(self.problems()))

    def test_tracer_diagnostic_fails(self):
        self.complete()
        problems = self.problems(log='app line\n' + LISTEN + '\n')
        self.assertEqual(len(problems), 1, problems)
        self.assertIn('PTRACE_LISTEN', problems[0])

    def test_attach_error_fails(self):
        self.complete()
        log = 'strace: attach: ptrace(PTRACE_SEIZE, 9): Operation not permitted\n'
        self.assertEqual(len(self.problems(log=log)), 1)

    def test_open_trace_fails(self):
        # A process whose trace ends mid-run: the tracer was gone before it exited.
        self.complete()
        self.folder.add(106, '1.0 write(4, "x", 1) = 1')
        problems = self.problems()
        self.assertEqual(len(problems), 1, problems)
        self.assertIn('trace.106', problems[0])

    def test_empty_trace_file_fails(self):
        self.complete()
        self.folder.add(107)
        self.assertEqual(len(self.problems()), 1)

    def test_detached_row_fails(self):
        self.complete()
        self.folder.add(108, '1.0 waitid(P_ALL, 0,  <detached ...>', '2.0 +++ exited with 0 +++')
        problems = self.problems()
        self.assertEqual(len(problems), 1, problems)
        self.assertIn('detached', problems[0])

    def test_missing_root_trace_fails(self):
        self.complete()
        self.assertIn('trace.999', ' '.join(self.problems(root=999)))

    def test_killed_tracer_trace_fails(self):
        # The shape of the m8-gdcon-green disconnect run: every trace stops
        # at the same moment, the root's included.
        self.folder.add(100, '1.0 execve("/app") = 0', '2.4 sendto(5, "x", 1) = 1')
        self.folder.add(101, '2.4 --- stopped by SIGTERM ---')
        problems = self.problems(log=LISTEN + '\n')
        self.assertEqual(len(problems), 3, problems)


class TracerTest(unittest.TestCase):
    def test_child_identity_and_exit(self):
        with child_with_stdin([sys.executable, '-c', 'import sys; sys.stdin.read()']) as child:
            identity = tc.process_identity(child.pid)
            self.assertEqual(identity[0], child.pid)
            self.assertTrue(tc.alive(identity))
            child.stdin.close()
            # A zombie (exited, not yet reaped) counts as gone.
            self.assertTrue(tc.wait_gone(identity, timeout=CHILD_TIMEOUT))
        self.assertFalse(tc.alive(identity))

    def test_reused_pid_is_not_the_same_process(self):
        identity = tc.process_identity(os.getpid())
        self.assertTrue(tc.alive(identity))
        self.assertFalse(tc.alive((identity[0], identity[1] + 1)))

    def test_tracer_of_untraced_process_is_none(self):
        self.assertIsNone(tc.tracer_of(os.getpid(), timeout=0))

    def test_tracer_of_traced_process(self):
        command = [tc.STRACE, '-D', '-qq', '-e', 'trace=none', '-o', os.devnull,
                   sys.executable, '-c', 'import sys; sys.stdin.read()']
        with child_with_stdin(command) as child:
            tracer = tc.tracer_of(child.pid, timeout=30)
            self.assertIsNotNone(tracer)
            self.assertNotEqual(tracer[0], child.pid)
            self.assertTrue(tc.alive(tracer))
        self.assertTrue(tc.wait_gone(tracer, timeout=30))


class CheckTraceCompleteTest(unittest.TestCase):
    """The whole check on a real traced run, and its negative control."""

    def run_traced(self, folder, kill_tracer):
        log = folder / 'stderr.log'
        command = [tc.STRACE, '-D', '-ff', '-ttt', '-e', 'trace=%process,write', '-o',
                   str(folder / 'trace'), 'sh', '-c', 'read x; (true); echo done']
        with log.open('w') as err, child_with_stdin(command, stdout=subprocess.DEVNULL,
                                                   stderr=err) as child:
            tracer = tc.tracer_of(child.pid, timeout=30)
            self.assertIsNotNone(tracer)
            if kill_tracer:
                tc.kill_tracer(tracer)
                self.assertTrue(tc.wait_gone(tracer, timeout=30))
            child.stdin.write(b'\n')
            child.stdin.close()
            self.assertEqual(child.wait(timeout=CHILD_TIMEOUT), 0)
        return tc.check_trace_complete(folder, 'trace', log, child.pid, tracer)

    def test_traced_run_passes(self):
        with tempfile.TemporaryDirectory() as tmp:
            summary = self.run_traced(Path(tmp), kill_tracer=False)
            self.assertGreaterEqual(summary['trace_files'], 2)
            self.assertEqual(summary['tracer'].split()[0:3], ['strace', '--', 'version'])

    def test_killed_tracer_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaises(AssertionError) as raised:
                self.run_traced(Path(tmp), kill_tracer=True)
            self.assertIn('trace.', str(raised.exception))


class CheckTraceTest(unittest.TestCase):
    """check_trace: a negative-control case passes only when the check fails."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        (self.root / 'stderr.log').write_text('')
        self.gone = (999999999, 0)  # never alive: the tracer has finished

    def tearDown(self):
        self.tmp.cleanup()

    def test_complete_trace(self):
        TraceFolder(self.root).add(5, '1.0 +++ exited with 0 +++')
        args = (self.root, 'trace', self.root / 'stderr.log', 5, self.gone)
        self.assertTrue(tc.check_trace(*args)['tracer_attached_to_end'])
        with self.assertRaises(AssertionError):
            tc.check_trace(*args, tracer_killed=True)

    def test_incomplete_trace(self):
        TraceFolder(self.root).add(5, '1.0 write(1, "x", 1) = 1')
        args = (self.root, 'trace', self.root / 'stderr.log', 5, self.gone)
        with self.assertRaises(AssertionError):
            tc.check_trace(*args)
        control = tc.check_trace(*args, tracer_killed=True)
        self.assertIn('trace.5', control['problems'][0])

    def test_never_traced(self):
        with self.assertRaises(AssertionError):
            tc.check_trace(self.root, 'trace', self.root / 'stderr.log', 5, None)

    def test_record_trace_check(self):
        TraceFolder(self.root).add(5, '1.0 +++ exited with 0 +++')
        args = (self.root, 'trace', self.root / 'stderr.log', 5, self.gone)
        self.assertTrue(tc.record_trace_check(*args))
        self.assertTrue(json.loads((self.root / 'trace-complete.json').read_text())['ok'])
        self.assertFalse(tc.record_trace_check(*args, tracer_killed=True))
        record = json.loads((self.root / 'trace-complete.json').read_text())
        self.assertFalse(record['ok'])
        self.assertIn('passed although', record['problems'][0])

    def test_record_incomplete_trace(self):
        TraceFolder(self.root).add(5, '1.0 write(1, "x", 1) = 1')
        args = (self.root, 'trace', self.root / 'stderr.log', 5, self.gone)
        self.assertFalse(tc.record_trace_check(*args))
        self.assertIn('trace.5', json.loads((self.root / 'trace-complete.json').read_text())
                      ['problems'][0])
        self.assertTrue(tc.record_trace_check(*args, tracer_killed=True))

    def run_tracer_kill_control(self):
        log = self.root / 'browser.log'
        log.write_text('first\n')
        command = [sys.executable, '-c', 'import sys; sys.stdin.read()']
        with child_with_stdin(command) as probe, child_with_stdin(command) as tracer:
            identity = tc.process_identity(tracer.pid)
            log.write_text('first\nALLOY_DISPLAY_START 4 1\n')
            tc.kill_tracer_on_row(log, 'ALLOY_DISPLAY_START ', probe, identity, timeout=30)
            self.assertEqual(tracer.wait(timeout=CHILD_TIMEOUT), -9)
            self.assertIsNone(probe.poll())

    def test_kill_tracer_on_row(self):
        self.run_tracer_kill_control()

    def test_kill_tracer_on_row_needs_the_row(self):
        log = self.root / 'browser.log'
        log.write_text('first\n')
        with child_with_stdin([sys.executable, '-c', 'pass']) as probe:
            probe.wait(timeout=CHILD_TIMEOUT)
            with self.assertRaises(AssertionError):
                tc.kill_tracer_on_row(log, 'ALLOY_DISPLAY_START ', probe, self.gone, timeout=30)

    def test_tracer_and_probe_reaped_when_control_raises(self):
        probe, tracer = Mock(), Mock()
        probe.poll.return_value = tracer.poll.return_value = None
        with patch.object(subprocess, 'Popen', side_effect=[probe, tracer]), \
             patch.object(tc, 'process_identity'), \
             patch.object(tc, 'kill_tracer_on_row', side_effect=ValueError('control failed')), \
             self.assertRaisesRegex(ValueError, 'control failed'):
            self.run_tracer_kill_control()
        for child in (probe, tracer):
            with self.subTest(child=child):
                child.stdin.close.assert_called_once()
                self.assertTrue(child.wait.called)
                self.assertTrue(all(call.kwargs.get('timeout', 0) > 0
                                    for call in child.wait.call_args_list))

    def test_split_mode(self):
        self.assertEqual(tc.split_mode('capture'), ('capture', False))
        self.assertEqual(tc.split_mode('capture+tracer-killed'), ('capture', True))
        with self.assertRaises(AssertionError):
            tc.split_mode('capture+other')


if __name__ == '__main__':
    unittest.main()
