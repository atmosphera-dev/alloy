# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Private app-owned virtual audio service; never the user's desktop server."""
from pathlib import Path
import subprocess
import time


class AudioService:
    def __init__(self, root: Path, env, socket_path=None):
        root.mkdir(parents=True, exist_ok=False)
        self.socket = socket_path if socket_path is not None else root / 'pulse.socket'
        config = root / 'pulse.conf'
        config.write_text('load-module module-null-sink sink_name=alloy_app rate=48000 channels=2 format=float32le\n'
            f'load-module module-native-protocol-unix socket={self.socket} auth-anonymous=1\n'
            'set-default-sink alloy_app\nset-default-source alloy_app.monitor\n')
        self.log = (root / 'service-stdio.log').open('xb')
        # The fixture communicates only through this dedicated socket, not
        # the login session's singleton org.PulseAudio1 D-Bus name.
        try:
            self.process = subprocess.Popen(['pulseaudio', '-n', '-F', str(config),
                '--daemonize=no', '--exit-idle-time=-1', '--use-pid-file=no',
                '--disable-shm=yes', '--log-target=file:' + str(root / 'service.log')],
                env=dict(env, DBUS_SESSION_BUS_ADDRESS='disabled:'),
                stdout=self.log, stderr=subprocess.STDOUT)
        except OSError:
            self.log.close()
            raise
        try:
            deadline = time.monotonic() + 20
            while not self.socket.exists():
                assert self.process.poll() is None, 'private Pulse service exited'
                assert time.monotonic() < deadline, 'private Pulse service startup timed out'
                time.sleep(0.05)
        except BaseException:
            self.close()
            raise
        self.server = 'unix:' + str(self.socket)

    def close(self):
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(timeout=15)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=15)
        self.log.close()
