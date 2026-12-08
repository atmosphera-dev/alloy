# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Desktop isolation observations shared by the standalone and Ark probes."""
from contextlib import ExitStack
import os
from pathlib import Path
import select
import socket
import subprocess

from .session import OwnedProcesses


def entries(pid):
    raw = subprocess.check_output(['sudo', '-n', 'cat', f'/proc/{pid}/environ'])
    return dict(v.decode().split('=', 1) for v in raw.split(b'\0') if b'=' in v)


def handles(pid):
    listing = subprocess.check_output(['sudo', '-n', 'ls', '-1l', f'/proc/{pid}/fd'], text=True)
    return set(listing.split())


class DesktopIsolation(ExitStack):
    def poison(self, root, wayland=None):
        self.listeners = {}
        fds = []
        for kind in ('wayland', 'x', 'bus'):
            server = self.enter_context(socket.socket(socket.AF_UNIX))
            server.bind(str(root / kind))
            server.listen()
            self.listeners[server] = kind
            first, second = socket.socketpair()
            self.enter_context(first)
            self.enter_context(second)
            fds.append(first.fileno())
        self.values = dict(WAYLAND_DISPLAY=str(root / 'wayland'), XDG_RUNTIME_DIR=str(root),
                           DISPLAY=':88', WAYLAND_SOCKET=str(fds[0]),
                           XAUTHORITY=str(root / 'x'), DBUS_SESSION_BUS_ADDRESS='unix:path=' + str(root / 'bus'),
                           DBUS_SYSTEM_BUS_ADDRESS='unix:path=' + str(root / 'bus'), XDG_SESSION_TYPE='wayland')
        if wayland is not None:
            # The reference app uses wl_display_connect(nullptr). Give only
            # that app its real preconnected display, while retaining all the
            # independent poison FDs and the poison display pathname.
            display = self.enter_context(socket.socket(socket.AF_UNIX))
            display.connect(wayland)
            self.values['WAYLAND_SOCKET'] = str(display.fileno())
            fds.append(display.fileno())
        self.handles = {os.readlink(f'/proc/self/fd/{fd}') for fd in fds}
        return self.values, tuple(fds)

    def check_app(self, pid):
        env = entries(pid)
        assert all(env.get(k) == v for k, v in self.values.items()), 'app inputs missing'
        assert self.handles <= handles(pid), 'app desktop descriptors missing'

    def check_listeners(self):
        connected = select.select(list(self.listeners), [], [], 0)[0]
        assert not connected, 'DESKTOP_SOCKET_CONNECTED: ' + ', '.join(self.listeners[s] for s in connected)

    def check_guest(self, pid, runtime, *, require_gpu=False):
        owned = OwnedProcesses(pid, Path(runtime))
        try:
            # Renderers fork from a zygote and can retain its command-line
            # title. Inspect every matching descendant regardless of title.
            assert {'wait-owner', 'supervisor', 'browser', 'zygote'} <= {row['role'] for row in owned.members}, owned.members
            for row in owned.members:
                pid = row['pid']
                env = entries(pid)
                assert not (set(self.values) - {'XDG_RUNTIME_DIR', 'DBUS_SYSTEM_BUS_ADDRESS'}).intersection(env), (
                    row, set(self.values).intersection(env))
                # A private disabled sentinel is not the app's bus endpoint.
                assert env.get('DBUS_SYSTEM_BUS_ADDRESS', 'disabled:') == 'disabled:', row
                runtime_dir = env.get('XDG_RUNTIME_DIR', '')
                assert not runtime_dir or runtime_dir.startswith('/dev/shm/'), (row, runtime_dir)
                assert not self.handles.intersection(handles(pid)), row
            self.check_listeners()
            if require_gpu:
                assert 'gpu-process' in owned.live_roles(), f'No live gpu-process in inspected snapshot: {owned.members}'
        except BaseException:
            owned.close()
            raise
        self.callback(owned.close)
        return owned
