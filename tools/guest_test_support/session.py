# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""SDK process control and exact owned process-exit observation."""
import json
import os
from pathlib import Path
import queue
import pwd
import re
import select
import signal
import subprocess
import threading
import time

from .display import environment
from .certificate import stage_nss_certificate


def descendants(pid):
    found = []
    pending = [pid]
    while pending:
        parent = pending.pop()
        try:
            tasks = list((Path('/proc') / str(parent) / 'task').iterdir())
        except FileNotFoundError:
            continue
        # Linux records children on the spawning thread, not just its group's
        # main thread. Session workers intentionally spawn outside app-side UI.
        for task in tasks:
            try:
                children = (task / 'children').read_text()
            except FileNotFoundError:
                continue
            for value in children.split():
                child = int(value)
                if child not in found:
                    found.append(child)
                    pending.append(child)
    return found


def process_role(arguments, executable=None, threads=lambda: ()):
    # Chromium rewrites /proc/cmdline to one space-separated process title.
    # Before that rewrite, the same flags are distinct NUL-separated arguments.
    fields = [field for field in arguments if field]
    if len(fields) == 1:
        title = fields[0]
        prefix = os.fsencode(executable) if executable is not None else title.split(b' ', 1)[0]
        fields = title[len(prefix):].split() if title.startswith(prefix) else []
    else:
        fields = fields[1:]  # argv[0] is a path, never a role token.
    for role in (b'--alloy-wait-owner', b'--alloy-supervisor'):
        if role in fields:
            return 'wait-owner' if role == b'--alloy-wait-owner' else 'supervisor'
    for field in fields:
        match = re.fullmatch(rb'--type=([a-z0-9-]+)', field)
        if match:
            role = match[1].decode()
            if role == 'zygote':
                # Linux can retain the zygote title after the child enters
                # its native main. Use positive, role-specific Chromium thread
                # identities; common child threads and ancestry cannot prove
                # that a renderer or GPU process was admitted.
                names = set(threads())
                if names & {'CrGpuMain', 'VizCompositorTh', 'GpuWatchdog'}:
                    return 'gpu-process'
                if names & {'CrRendererMain', 'Compositor', 'DedicatedWorker'}:
                    return 'renderer'
            return role
    return 'browser'


def process_threads(proc):
    try:
        tasks = list((proc / 'task').iterdir())
    except FileNotFoundError:
        return
    for task in tasks:
        try:
            yield (task / 'comm').read_text().rstrip('\n')
        except FileNotFoundError:
            continue


class OwnedProcesses:
    def __init__(self, app_pid, out):
        self.members = []
        self.handles = []
        for pid in descendants(app_pid):
            handle = None
            proc = Path('/proc') / str(pid)
            try:
                handle = os.pidfd_open(pid)
                exe = (proc / 'exe').resolve(strict=True)
                argv = (proc / 'cmdline').read_bytes().split(b'\0')
            except (FileNotFoundError, ProcessLookupError):
                if handle is not None:
                    os.close(handle)
                continue
            if exe not in {out / 'alloy_guest_host', out / 'alloy_guest_engine'}:
                os.close(handle)
                continue
            role = process_role(argv, str(exe), lambda: process_threads(proc))
            self.members.append({'pid': pid, 'exe': str(exe), 'role': role})
            self.handles.append(handle)

    def live_roles(self):
        roles = set()
        for entry, handle in zip(self.members, self.handles, strict=True):
            poll = select.poll()
            poll.register(handle, select.POLLIN)
            if not poll.poll(0):
                roles.add(entry['role'])
        return roles

    def kill(self, role):
        candidates = [(entry, fd) for entry, fd in zip(self.members, self.handles)
                      if entry['role'] == role]
        if not candidates:
            raise AssertionError(f'No actual admitted {role}: {self.members}')
        signal.pidfd_send_signal(candidates[0][1], signal.SIGKILL)
        return candidates[0][0]

    def kill_all(self, role):
        candidates = [(entry, fd) for entry, fd in zip(self.members, self.handles)
                      if entry['role'] == role]
        if not candidates:
            raise AssertionError(f'No actual admitted {role}: {self.members}')
        for entry, handle in candidates:
            signal.pidfd_send_signal(handle, signal.SIGKILL)
        return [entry for entry, handle in candidates]

    def exited(self, timeout=30):
        import select
        deadline = time.monotonic() + timeout
        for entry, handle in zip(self.members, self.handles):
            poll = select.poll()
            poll.register(handle, select.POLLIN)
            assert poll.poll(max(0, int((deadline - time.monotonic()) * 1000))), entry

    def close(self):
        for handle in self.handles:
            os.close(handle)
        self.handles.clear()


def kill_renderers(handles, wait_for_exit=True):
    """Signal original renderer identities; optionally observe their actual exit."""
    targets = [(row, fd) for row, fd in handles if row['role'] == 'renderer']
    assert targets, 'No captured renderer for the immediate-crash regression'
    for row, fd in targets:
        signal.pidfd_send_signal(fd, signal.SIGKILL)
    if not wait_for_exit:
        return [row for row, fd in targets]
    deadline = time.monotonic() + 30
    for row, fd in targets:
        event = select.poll()
        event.register(fd, select.POLLIN)
        assert event.poll(max(0, int((deadline - time.monotonic()) * 1000))), row
    return [row for row, fd in targets]


RENDERER_CRASH_ABORT = -10000


def navigate_after_crash(client, view, url, title):
    """The app reacts to one crash outcome with one new navigation, never a timer."""
    after = len(client.events)
    client.send(f'navigate guest {view} {url}')
    request = client.wait('guest', 'navigate-queued', after=after)['request']
    assert request > 0
    first = client.wait('guest', 'load', lambda value: value['view'] == view, after=after)
    assert first['request'] == request, first
    assert first['status'] in (200, RENDERER_CRASH_ABORT), first
    outcomes = [first]
    loaded = first
    if first['status'] == RENDERER_CRASH_ABORT:
        assert first['reason'] == 'renderer-crash', first
        # This is a new explicit app request made only in response to the abort.
        following = len(client.events)
        client.send(f'navigate guest {view} {url}')
        retry = client.wait('guest', 'navigate-queued', after=following)['request']
        assert retry > request
        loaded = client.wait('guest', 'load', lambda value: value['view'] == view,
                             after=following)
        assert loaded['request'] == retry and loaded['status'] == 200 and \
            loaded['document'] > first['document'], loaded
        outcomes.append(loaded)
    client.wait('guest', 'title', lambda value: value['view'] == view and
                value['document'] == loaded['document'] and value['title'] == title, after=after)
    return dict(after=after, outcomes=outcomes, loaded=loaded)


def assert_navigation_outcomes(client, observation):
    """Check after terminal close/reader drain, not a delay-based quiet window."""
    expected = observation['outcomes']
    view = expected[0]['view']
    actual = [value for value in client.events[observation['after']:]
              if value['name'] == 'guest' and value['event'] == 'load' and value['view'] == view]
    assert actual == expected, (actual, expected)


class Client:
    def __init__(self, out: Path, root: Path, flexible=False, trusted_certificate=None,
                 reserve_descriptors=None, launch_prefix=None, launch_environment=None,
                 encrypted_app=False, abort_callback=None, command=None):
        self.out = out
        self.root = root
        self.finished = False
        self.aborted = False
        self.trusted_certificate = trusted_certificate
        self.abort_callback = abort_callback
        if launch_environment is None:
            self.env = environment(root, out)
        else:
            root.mkdir(mode=0o700, parents=True, exist_ok=False)
            self.env = dict(launch_environment)
        if reserve_descriptors is not None:
            self.env['ALLOY_FIXTURE_FD_CEILING'] = str(reserve_descriptors)
        if trusted_certificate is not None:
            # Existing boundary probes use this same private OS/NSS input.
            # Trust only the generated fixture CA; never disable TLS validation.
            nss = root / 'data/pki/nssdb'
            nss.mkdir(parents=True, mode=0o700)
            with (root / 'certificate-input.log').open('x') as log:
                subprocess.run(['certutil', '-N', '--empty-password', '-d', 'sql:' + str(nss)],
                    env=self.env, stdout=log, stderr=subprocess.STDOUT, check=True, timeout=20)
                subprocess.run(['certutil', '-A', '-d', 'sql:' + str(nss), '-n', 'Alloy guest fixture',
                    '-t', 'C,,', '-i', str(trusted_certificate)], env=self.env,
                    stdout=log, stderr=subprocess.STDOUT, check=True, timeout=20)
        if command is None:
            command = [str(out / 'alloy_guest_sdk_consumer')]
            if flexible or encrypted_app:
                command += ['--flexible-encrypted' if encrypted_app else '--flexible', str(root / 'app-profile')]
        self.log = (root / 'consumer.log').open('x')
        self.stderr = (root / 'stderr.log').open('x')
        self.process = subprocess.Popen(list(launch_prefix or []) + command, cwd=out, env=self.env,
                                        stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=self.stderr, text=True, bufsize=1)
        self.events = []
        self.incoming = queue.Queue()

        def read():
            for line in self.process.stdout:
                self.log.write(line)
                self.log.flush()
                if line.startswith('GUEST_EVENT '):
                    self.incoming.put(json.loads(line.removeprefix('GUEST_EVENT ')))
            self.incoming.put(None)
        self.reader = threading.Thread(target=read, daemon=True)
        self.reader.start()

    def send(self, command):
        self.process.stdin.write(command + '\n')
        self.process.stdin.flush()

    def wait(self, name, event, predicate=lambda value: True, timeout=120, after=0):
        deadline = time.monotonic() + timeout
        while True:
            for value in self.events[after:]:
                if value['name'] == name and value['event'] == event and predicate(value):
                    return value
            left = deadline - time.monotonic()
            if left <= 0:
                raise AssertionError(f'Timed out: {name} {event}; {self.root}')
            try:
                value = self.incoming.get(timeout=min(left, 1))
            except queue.Empty:
                continue
            if value is None:
                raise AssertionError(f'SDK consumer exited {self.process.poll()}: {self.root}')
            self.events.append(value)

    def start(self, name='guest', policy='auto', mode='memory', required='unavailable', data=None):
        before = set(descendants(self.process.pid)) if self.trusted_certificate is not None else set()
        self.send(f'start {name} {policy} {mode} {required} {int(required == "unavailable")} {data or "-"}')
        prepared = self.wait(name, 'prepared')
        if self.trusted_certificate is not None and prepared['scratch'].startswith('verified-tmpfs'):
            self.stage_guest_certificate(before, name)
        return prepared

    def stage_guest_certificate(self, before, name):
        """Supply only the synthetic public CA to the actual RAM NSS owners."""
        roots = set()
        for pid in descendants(self.process.pid):
            if pid in before:
                continue
            proc = Path('/proc') / str(pid)
            try:
                if (proc / 'exe').resolve(strict=True) != self.out.resolve() / 'alloy_guest_host':
                    continue
                if process_role((proc / 'cmdline').read_bytes().split(b'\0'),
                                str(self.out.resolve() / 'alloy_guest_host')) != 'supervisor':
                    continue
                # The supervisor owns the authoritative RAM pin. Chromium
                # relocates/overwrites its initial environment for process
                # titles, so /proc/<browser>/environ is not a live config API.
                for descriptor in (proc / 'fd').iterdir():
                    try:
                        target = descriptor.readlink()
                    except FileNotFoundError:
                        continue
                    if str(target) == '/dev/shm':
                        roots.add(Path('/proc') / str(pid) / 'root/dev/shm')
            except (FileNotFoundError, ProcessLookupError):
                continue
        assert len(roots) == 1, 'Expected the one newly prepared supervisor RAM pin'
        scratch = roots.pop()
        # Preserve the proc magic-link traversal into this exact mount view;
        # realpath would collapse it back into the observer's /dev/shm.
        assert scratch.is_absolute()
        info = scratch.stat()
        assert info.st_dev != os.stat('/dev/shm').st_dev
        assert info.st_uid == os.getuid() and info.st_mode & 0o777 == 0o700
        backing = subprocess.run(['stat', '-f', '--format=%T', str(scratch)],
                                 text=True, capture_output=True, check=True).stdout.strip()
        assert backing == 'tmpfs', (scratch, backing)
        with (self.root / ('guest-certificate-input-' + name + '.log')).open('x') as log:
            for relative in ('home/.pki/nssdb', 'data/pki/nssdb'):
                stage_nss_certificate(int(scratch.parts[2]), relative, self.trusted_certificate,
                                      pwd.getpwuid(os.getuid()).pw_name, log, self.env)

    def active(self, name='guest'):
        return self.wait(name, 'state', lambda value: value['state'] == 'ACTIVE')

    def page(self, url, title, name='guest'):
        after = len(self.events)
        self.send(f'create {name} {url}')
        ready = self.wait(name, 'view-ready', after=after)
        return self.wait(name, 'title',
                         lambda value: value['view'] == ready['view'] and value['title'] == title,
                         after=after)

    def closed(self, name='guest', reason='closed'):
        return self.wait(name, 'closed', lambda value: value['reason'] == reason)

    def finish(self):
        if self.finished:
            return
        # On failure, __exit__ aborts and joins the reader before closing sinks.
        if self.process.poll() is None:
            self.send('quit')
        if not self.process.stdin.closed:
            self.process.stdin.close()
        code = self.process.wait(timeout=120)
        self.reader.join(timeout=10)
        assert not self.reader.is_alive()
        while not self.incoming.empty():
            value = self.incoming.get_nowait()
            if value is not None:
                self.events.append(value)
        (self.root / 'events.json').write_text(json.dumps(self.events, indent=2) + '\n')
        assert code == 0, (code, self.root)
        assert any(v['event'] == 'finished' for v in self.events)
        self.finished = True
        self.process.stdout.close()
        self.log.close()
        self.stderr.close()

    def abort(self):
        self.aborted = True
        if self.process.poll() is None:
            if getattr(self, 'abort_callback', None):
                self.abort_callback(self.process)
            else:
                handle = os.pidfd_open(self.process.pid)
                signal.pidfd_send_signal(handle, signal.SIGKILL)
                os.close(handle)
            self.process.wait(timeout=30)
        self.reader.join(timeout=10)
        assert not self.reader.is_alive(), 'Consumer reader did not stop'
        self.process.stdin.close()
        self.process.stdout.close()
        self.log.close()
        self.stderr.close()

    def __enter__(self):
        return self

    def __exit__(self, error_type, error, traceback):
        if error is not None:
            try:
                self.abort()
            except BaseException as cleanup:
                error.add_note('Consumer cleanup also failed: ' + repr(cleanup))
            return False
        if self.aborted:
            return False  # An intentional app-death test already collected it.
        try:
            self.finish()  # Also validate a consumer that has already exited.
        except BaseException as original:
            try:
                self.abort()
            except BaseException as cleanup:
                original.add_note('Consumer cleanup also failed: ' + repr(cleanup))
            raise
