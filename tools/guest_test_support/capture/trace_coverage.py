#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Note (8): an strace control counts only when its trace covers the whole run.

The harnesses trace with `strace -D -ff -o <folder>/<prefix>`: one file per
task. A trace is complete when
- the tracer printed no diagnostics (attach or ptrace errors such as strace
  6.8's PTRACE_LISTEN EIO abort, after which it detaches every tracee);
- every task's file ends with its exit record (`+++ exited with N +++`,
  `+++ killed by SIG... +++` or `+++ superseded by execve ... +++`), which
  strace writes only while still attached when the task ends. On exec
  supersession, the successor must also be covered by a trace file;
- the app's own (root) task has such a file;
- no row shows a task detached mid-call (`<detached ...>`).
A tracer killed or quitting mid-run leaves open files, so the check fails.
"""
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import time

# With strace 6.8 the known PTRACE_LISTEN failure invalidates the trace.
# Use strace 7.3 with upstream fix 3a4f0c7c39 or newer for this boundary.
STRACE = os.environ.get('M8_STRACE', 'strace')
EXIT_RECORD = re.compile(
    r'^(?:[0-9]+(?:\.[0-9]+)? )?\+\+\+ (?:exited with -?[0-9]+'
    r'|killed by SIG[A-Z0-9]+(?: \(core dumped\))?'
    r'|superseded by execve in pid (?P<successor>[0-9]+)) \+\+\+$')
DIAGNOSTIC = re.compile(r'^\S*strace: ')


def tracer_diagnostics(log_text):
    """The tracer's own error lines in a log it shares with the app."""
    return [row for row in log_text.splitlines() if DIAGNOSTIC.match(row)]


def last_row(path):
    rows = [row for row in path.read_text(errors='replace').splitlines() if row.strip()]
    return rows[-1] if rows else ''


def trace_files(folder, prefix):
    return sorted(p for p in Path(folder).glob(f'{prefix}.*')
                  if p.name[len(prefix) + 1:].isdigit())


def trace_problems(folder, prefix, log_text, root_pid):
    """Everything that makes the trace incomplete; empty when it is whole."""
    files = trace_files(folder, prefix)
    if not files:
        return [f'no trace files {prefix}.* in {folder}']
    problems = [f'tracer diagnostic: {row}' for row in tracer_diagnostics(log_text)]
    root = Path(folder) / f'{prefix}.{root_pid}'
    if not root.is_file():
        problems.append(f'no trace of the app task {root.name}')
    names = {path.name for path in files}
    for path in files:
        row = last_row(path)
        terminal = EXIT_RECORD.match(row)
        if terminal is None:
            problems.append(f'{path.name} ends without an exit record: {row[:120]!r}')
        elif pid := terminal['successor']:
            successor = f'{prefix}.{pid}'
            # The same loop validates this file's terminal record as well.
            if successor not in names:
                problems.append(f'{path.name} is superseded by missing {successor}')
        detached = [r for r in path.read_text(errors='replace').splitlines()
                    if '<detached ...>' in r]
        if detached:
            problems.append(f'{path.name} detached mid-call: {detached[0][:120]!r}')
    return problems


def process_identity(pid):
    """(pid, start time in clock ticks): survives pid reuse; None if gone."""
    try:
        stat = Path(f'/proc/{pid}/stat').read_text()
    except (FileNotFoundError, ProcessLookupError):
        return None
    fields = stat[stat.rindex(')') + 2:].split()
    return (pid, int(fields[19]))


def alive(identity):
    """True while that exact process exists and hasn't exited (zombie)."""
    try:
        stat = Path(f'/proc/{identity[0]}/stat').read_text()
    except (FileNotFoundError, ProcessLookupError):
        return False
    fields = stat[stat.rindex(')') + 2:].split()
    return fields[0] not in ('Z', 'X') and int(fields[19]) == identity[1]


def wait_gone(identity, timeout):
    """Wait until the process is gone; a waiting timeout, not a speed check."""
    deadline = time.monotonic() + timeout
    while alive(identity):
        if time.monotonic() >= deadline:
            return False
        time.sleep(0.05)
    return True


def tracer_of(pid, timeout):
    """The identity of the process tracing |pid| (strace -D runs as a
    grandchild that seizes it right after start), or None."""
    deadline = time.monotonic() + timeout
    while True:
        try:
            status = Path(f'/proc/{pid}/status').read_text()
        except (FileNotFoundError, ProcessLookupError):
            return None
        tracer = int(re.search(r'^TracerPid:\s*(\d+)$', status, re.M).group(1))
        if tracer:
            return process_identity(tracer)
        if time.monotonic() >= deadline:
            return None
        time.sleep(0.02)


def kill_tracer(identity):
    """Negative control: SIGKILL the tracer mid-run."""
    assert alive(identity), identity
    os.kill(identity[0], signal.SIGKILL)


def tracer_version():
    return subprocess.run([STRACE, '-V'], capture_output=True, text=True,
                          check=True).stdout.splitlines()[0]


def check_trace_complete(folder, prefix, log_path, root_pid, tracer, timeout=60):
    """Asserts the trace of the run rooted at |root_pid| is whole, after the
    tracer (|tracer|, from tracer_of) has finished. Returns a summary."""
    assert tracer is not None, 'the app was never traced'
    finished = wait_gone(tracer, timeout)
    problems = [] if finished else [f'tracer {tracer[0]} still running']
    problems += trace_problems(folder, prefix, Path(log_path).read_text(errors='replace'),
                               root_pid)
    assert not problems, problems[:8]
    return {'trace_files': len(trace_files(folder, prefix)), 'tracer': tracer_version(),
            'tracer_attached_to_end': True}


def check_trace(folder, prefix, log_path, root_pid, tracer, tracer_killed=False):
    """check_trace_complete for a normal case; for the negative control (the
    harness killed the tracer mid-run) the check must fail instead."""
    if not tracer_killed:
        return check_trace_complete(folder, prefix, log_path, root_pid, tracer)
    try:
        check_trace_complete(folder, prefix, log_path, root_pid, tracer)
    except AssertionError as error:
        return {'negative_control': 'trace check failed as required',
                'problems': list(error.args[0])}
    raise AssertionError('trace check passed although the tracer was killed')


def record_trace_check(case_dir, prefix, log_path, root_pid, tracer, tracer_killed=False):
    """check_trace for a case run by a regular-view harness, recorded in
    <case>/trace-complete.json (check_no_native.py requires it). Returns True
    when the case's expectation holds (a whole trace, or for the negative
    control a failing check)."""
    try:
        result = dict(ok=True, **check_trace(case_dir, prefix, log_path, root_pid, tracer,
                                             tracer_killed))
    except AssertionError as error:
        result = dict(ok=False, problems=[str(p) for p in error.args] or [repr(error)])
    (Path(case_dir) / 'trace-complete.json').write_text(json.dumps(result, indent=1) + '\n')
    return result['ok']


def kill_tracer_on_row(log_path, prefix, process, tracer, timeout=60):
    """Negative control for a harness that only waits for its probe: kill
    the tracer once the probe printed a row starting with |prefix| (the
    capture is running). A waiting timeout, not a speed check."""
    deadline = time.monotonic() + timeout
    while not any(row.startswith(prefix) for row in
                  Path(log_path).read_text(errors='replace').splitlines()):
        assert process.poll() is None, ('probe exited before', prefix)
        assert time.monotonic() < deadline, ('no row', prefix)
        time.sleep(0.05)
    kill_tracer(tracer)


def split_mode(spec):
    """'capture+tracer-killed' -> ('capture', True): a case run as the
    negative control; plain 'capture' -> ('capture', False)."""
    mode, _, control = spec.partition('+')
    assert control in ('', 'tracer-killed'), spec
    return mode, control == 'tracer-killed'
