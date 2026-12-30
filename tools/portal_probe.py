#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Run a browser command on a private session bus and fail if it asks the
desktop's portals about the network: one of them is told every requested URL.

Example: portal_probe.py --seconds 20 -- ./cefclient --enable-features=SystemProxyResolver URL
The command must load a page; it is stopped after the given time.
"""
import argparse
import os
import signal
import subprocess
import sys
import tempfile
import time

FORBIDDEN = ('org.freedesktop.portal.ProxyResolver', 'org.freedesktop.portal.NetworkMonitor')
MARKER = 'org.alloy.PortalProbe'


def forbidden_calls(log):
    """Lines of a dbus-monitor log that name a forbidden portal."""
    return [line.strip() for line in log.splitlines() if any(name in line for name in FORBIDDEN)]


def stop(process):
    if process.poll() is None:
        os.killpg(process.pid, signal.SIGTERM)
        try:
            process.wait(10)
        except subprocess.TimeoutExpired:
            os.killpg(process.pid, signal.SIGKILL)
            process.wait(10)


def call_marker(env):
    """A call the monitor must have seen, or its silence proves nothing."""
    subprocess.run(['dbus-send', '--session', '--dest=org.freedesktop.DBus', '--print-reply',
                    '/org/freedesktop/DBus', 'org.freedesktop.DBus.NameHasOwner', f'string:{MARKER}'],
                   env=env, check=True, stdout=subprocess.DEVNULL, timeout=10)


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--seconds', type=int, default=20)
    parser.add_argument('command', nargs='+')
    args = parser.parse_args()
    if 'PORTAL_PROBE_INNER' not in os.environ:
        env = dict(os.environ, PORTAL_PROBE_INNER='1')
        return subprocess.call(['dbus-run-session', '--', sys.executable, *sys.argv], env=env)
    env = dict(os.environ)
    with tempfile.TemporaryFile('w+') as log:
        monitor = subprocess.Popen(['dbus-monitor', '--session'], stdout=log, env=env,
                                   start_new_session=True)
        browser = None
        try:
            time.sleep(1)
            call_marker(env)
            browser = subprocess.Popen(args.command, env=env, start_new_session=True)
            time.sleep(args.seconds)
            running = browser.poll() is None
            stop(browser)
            call_marker(env)
            time.sleep(1)
        finally:
            if browser:
                stop(browser)
            stop(monitor)
        log.seek(0)
        text = log.read()
    if text.count(MARKER) < 2:
        print('FAIL portal-probe: the bus monitor missed its own marker')
        return 1
    if not running:
        print('FAIL portal-probe: the browser exited early')
        return 1
    found = forbidden_calls(text)
    for line in found:
        print('FAIL portal-probe:', line)
    if not found:
        print('PASS portal-probe')
    return bool(found)


if __name__ == '__main__':
    sys.exit(main())
