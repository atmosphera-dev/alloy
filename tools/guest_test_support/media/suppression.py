# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Ordered markers for the cloud compositor suppression fixtures."""
import os
import signal
import time

from .coverage import PresentationCoverage, contains
from .visibility import inspect


def app_us():
    return time.monotonic_ns() // 1000


def hide(compositor):
    compositor.send_signal(signal.SIGSTOP)
    deadline = time.monotonic() + 10
    while True:
        stopped = os.waitid(os.P_PID, compositor.pid, os.WSTOPPED | os.WNOHANG)
        if stopped is not None:
            assert stopped.si_status == signal.SIGSTOP, stopped
            return app_us()
        assert compositor.poll() is None and time.monotonic() < deadline, 'Compositor never stopped'
        time.sleep(.01)


def show(compositor):
    at = app_us()
    compositor.send_signal(signal.SIGCONT)
    return at


def assert_classified(rows, hidden, shown=None, *, end=None, confirmed=False):
    """Classify a suppression by its own callbacks and a credited presentation after show."""
    end = rows[-1]['app_us'] if end is None else end
    boundary = end if shown is None else shown
    assert hidden < boundary <= end, (hidden, shown, end)
    check = inspect(rows, observation_end_app_us=end)
    invalid = next((row for row in check['invalid_intervals'] if 'Frame callbacks ' in row['reason'] and
                    max(row['start_app_us'], hidden) < min(row['end_app_us'], boundary) and
                    (shown is None or row['end_app_us'] >= shown)), None)
    assert invalid, (hidden, boundary, check['invalid_intervals'])

    coverage = PresentationCoverage()
    for row in rows:
        coverage.observe(row)
    valid = coverage.intervals(rows[0]['app_us'], end, confirmed=confirmed)
    commits = {}
    before = resumed = None
    for row in rows:
        if row['event'] == 'surface-commit':
            commits[row['commit']] = row
        if row['event'] != 'presentation-feedback':
            continue
        at = row['presented_app_us']
        commit = commits.get(row['commit'])
        if not commit or commit['submitted_app_us'] > at or not contains(valid, at):
            continue
        if row['app_us'] < hidden:
            before = row
        elif shown is not None and shown <= commit['submitted_app_us'] <= at:
            resumed = row
            break
    assert before and (shown is None or resumed), (before, resumed, valid)
    return dict(hide_app_us=hidden, show_app_us=shown, invalid_callback_interval=invalid,
                before=before, resumed=resumed)
