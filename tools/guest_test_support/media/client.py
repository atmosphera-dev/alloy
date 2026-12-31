# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""App media consumer control, shared by cloud and dedicated GPU fixtures."""
from contextlib import ExitStack
import json
import os
import select
import subprocess
import time
from guest_test_support.display import environment
from .devices import AudioService


class Client:
    def __init__(self, out, evidence, playback=False, arguments=(), *, launch_environment=None, pass_fds=()):
        env = environment(evidence / 'runtime', out)
        env.update(launch_environment or {})
        with ExitStack() as resources:
            self.audio = AudioService(evidence / 'audio-service', env) if playback else None
            if self.audio:
                resources.callback(self.audio.close)
                env['PULSE_SERVER'] = self.audio.server
                env['PULSE_SINK'] = 'alloy_app'
            self.log = (evidence / 'consumer.log').open('xb')
            resources.callback(self.log.close)
            self.process = subprocess.Popen([str(out / 'alloy_guest_media_consumer'), *arguments],
                cwd=out, env=env, pass_fds=pass_fds, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            self.events = []
            self.buffer = b''
            self._resources = resources.pop_all()

    def send(self, text):
        self.process.stdin.write((text + '\n').encode())
        self.process.stdin.flush()

    def pump(self, timeout=1):
        if not select.select([self.process.stdout], [], [], timeout)[0]:
            return
        data = os.read(self.process.stdout.fileno(), 262144)
        assert data, f'consumer exited {self.process.poll()}'
        self.log.write(data)
        self.log.flush()
        self.buffer += data
        while b'\n' in self.buffer:
            line, self.buffer = self.buffer.split(b'\n', 1)
            if line.startswith(b'GUEST_MEDIA_EVENT '):
                value = json.loads(line.removeprefix(b'GUEST_MEDIA_EVENT '))
                assert value['event'] not in ('unavailable', 'invalid-command', 'player-error'), value
                self.events.append(value)

    def wait(self, kind, predicate=lambda _: True, after=0, timeout=60, missing=None):
        deadline = time.monotonic() + timeout
        while True:
            for value in self.events[after:]:
                if value['event'] == kind and predicate(value):
                    return value
            assert time.monotonic() < deadline, missing or (kind, self.events[-10:])
            self.pump(0.1)

    def run_for(self, seconds):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            self.pump(min(0.1, deadline - time.monotonic()))

    def command(self, text, event, predicate=lambda _: True):
        after = len(self.events)
        self.send(text)
        return self.wait(event, predicate, after=after)

    def finish(self):
        self.send('quit')
        self.wait('finished')
        assert self.process.wait(timeout=30) == 0

    def dispose(self):
        try:
            if self.process.poll() is None:
                try:
                    self.send('quit')
                    self.process.wait(timeout=30)
                except (OSError, subprocess.TimeoutExpired):
                    self.process.kill()
                    self.process.wait(timeout=30)
        finally:
            self._resources.close()
