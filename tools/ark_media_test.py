#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Run the Alloy guest hardware test from a Wayland desktop session."""
import argparse
from contextlib import contextmanager, ExitStack
import ctypes
import datetime
import fcntl
import functools
import hashlib
import http.server
import json
import os
from pathlib import Path
import platform
import pwd
import re
import select
import shutil
import signal
import stat
import subprocess
import sys
import threading
import tempfile
import time
import traceback

from guest_test_support.media.visibility import LiveWarning
from guest_test_support.media import desktop_impact, mux_timing, receipts as grading_receipts
from guest_test_support.media.coverage import PresentationCoverage, complement, contains, merged

DIAGNOSTIC_BUNDLE = 'ark-media-diagnostics-v1'
DIAGNOSTIC_ENV = 'ALLOY_ARK_MEDIA_DIAGNOSTICS'
DIAGNOSTIC_PREFIX = b'GUEST_MEDIA_DIAGNOSTIC '
DIAGNOSTIC_RESULTS = 'media-diagnostics.jsonl'


class RunFailure(RuntimeError):
    pass


class OutputUnavailable(RunFailure):
    def __init__(self, app_us=None, detail=None):
        self.app_us = app_us if app_us is not None else time.monotonic_ns() // 1000
        self.detail = detail
        super().__init__('screen or sound output went away at ' + local_app_time(self.app_us))


def local_app_time(app_us):
    at = datetime.datetime.now().astimezone() + datetime.timedelta(
        microseconds=app_us - time.monotonic_ns() // 1000)
    return at.strftime('%Y-%m-%d %H:%M:%S %Z')


def wall_time():
    # Linux BOOTTIME includes system suspend without wall-clock/NTP jumps. App
    # observations stay on their original monotonic clock; only the cap uses it.
    return time.clock_gettime(time.CLOCK_BOOTTIME)


def require(condition, message):
    if not condition:
        raise RunFailure(message)


def save(path, value):
    path.write_text(json.dumps(value, indent=2) + '\n')


def sha256(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


ACCEPTANCE_STREAM_SUPPORT = (
    'guest_stream_probe.py', 'workspace.py',
    'testdata/guest-stream/child.html', 'testdata/guest-stream/damage.html',
    'testdata/guest-stream/frames.html', 'testdata/guest-stream/input.html',
)
ACCEPTANCE_STREAM_CONSUMER = 'alloy_guest_stream_consumer'


def verify_bundle(root):
    require(root == root.resolve(), 'Use the real bundle directory, not a symlink.')
    manifest = root / 'SHA256SUMS'
    require(manifest.is_file(), 'The bundle manifest is missing. Ask for a fresh bundle.')
    names = set()
    for line in manifest.read_text().splitlines():
        digest, name = line.split('  ', 1)
        relative = Path(name)
        require(re.fullmatch('[0-9a-f]{64}', digest) and not relative.is_absolute()
                and '..' not in relative.parts and name not in names, 'Invalid bundle manifest.')
        names.add(name)
        path = root / relative
        require(path.resolve().is_relative_to(root) and path.is_file(),
                f'Missing bundle file: {name}. Runtime may have been cleaned up.')
        require(sha256(path) == digest, f'Checksum mismatch: {name}. Do not run this bundle.')
    require({'runtime/libcef.so', 'runtime/alloy_guest_host', 'runtime/alloy_guest_engine',
             'runtime/alloy_guest_media_consumer', 'fixtures/source.mp4', 'fixtures/player.html',
             'support/ark_media_test.py', 'run-guest-test', 'support/bundle.json'} <= names,
            'The bundle manifest does not contain all required run inputs.')
    metadata = json.loads((root / 'support/bundle.json').read_text())
    require((metadata['configuration'] == 'Release_Alloy' and 'diagnostic_format' not in metadata)
            or is_diagnostic_bundle(metadata), 'Unknown bundle configuration.')
    if metadata.get('desktop_impact'):
        require({f'runtime/{desktop_impact.PROBE}', 'support/guest_test_support/media/desktop_impact.py'} <= names,
                'The desktop-impact inputs are missing from the checked manifest.')
    if metadata.get('acceptance_identity'):
        hardware_inputs = {
            'run-guest-gpu-recovery', 'support/guest_gpu_recovery_probe.py',
            'support/guest_test_support/media/client.py', 'support/guest_test_support/media/devices.py',
            f'runtime/{ACCEPTANCE_STREAM_CONSUMER}',
            *(f'support/{name}' for name in ACCEPTANCE_STREAM_SUPPORT),
        }
        require(hardware_inputs <= names,
                'GPU recovery, exhaustion and stream inputs are missing from the checked manifest.')
    return metadata


def is_diagnostic_bundle(metadata):
    return (metadata.get('configuration') == 'Verify_Alloy'
            and metadata.get('diagnostic_format') == DIAGNOSTIC_BUNDLE)


def select_sink(sinks, default_name, cards):
    message = (f'Current default output "{default_name or "none"}" is not a real ALSA hardware sink. '
               'Choose a real ALSA hardware output (alsa_output.*) as your default, then retry. '
               'Null, virtual and network outputs cannot be used; this script changes no audio settings.')
    matches = [sink for sink in sinks if sink.get('name') == default_name]
    require(len(matches) == 1 and bool(re.fullmatch(r'alsa_output\.[a-zA-Z0-9_.:-]+', default_name)), message)
    sink = matches[0]
    sink_properties = sink.get('properties', {})
    card_id = sink.get('card', sink_properties.get('device.id', ''))
    associated = [card for card in cards if str(card.get('index')) == str(card_id)]
    require(str(card_id).isdecimal() and len(associated) == 1, message)
    card = associated[0]
    properties = dict(card.get('properties', {}), **sink_properties)
    alsa_card = str(properties.get('alsa.card', properties.get('api.alsa.card', '')))
    require(alsa_card.isdecimal() and properties.get('device.api', 'alsa') == 'alsa'
            and properties.get('device.class', 'sound') == 'sound', message)
    require(sink.get('monitor_source_name', sink.get('monitor_source')) == default_name + '.monitor',
            f'The current hardware output "{default_name}" needs its matching audio monitor before this test can run.')
    profile = card.get('active_profile')
    if isinstance(profile, dict):
        profile = profile.get('name')
    return sink, dict(name=default_name,
        card=dict(index=card['index'], name=card.get('name'), alsa_card=alsa_card),
        profile=profile, sample_specification=sink.get('sample_specification'),
        reported_latency=sink.get('latency'), configured_latency=sink.get('configured_latency'))


def capture(command, timeout=30, **kwargs):
    try:
        return subprocess.check_output(command, stderr=subprocess.PIPE, timeout=timeout, **kwargs)
    except (OSError, subprocess.SubprocessError) as error:
        raise RunFailure(f'Cannot query {command[0]}: {error}') from error


def verify_audio_route(pid, hardware):
    env = dict(os.environ, PULSE_SERVER=hardware['audio_server'])
    try:
        streams = json.loads(capture(['pactl', '--format=json', 'list', 'sink-inputs'], env=env))
    except RunFailure as error:
        raise OutputUnavailable(detail=str(error)) from error
    ours = [stream for stream in streams if str(stream.get('properties', {}).get('application.process.id')) == str(pid)]
    try:
        require(len(ours) == 1 and int(ours[0]['sink']) == int(hardware['sink']['index']),
                'The reference app is not connected to the selected hardware output. No virtual or different-device result will be accepted.')
    except RunFailure as error:
        raise OutputUnavailable(detail=str(error)) from error


def wayland_session(env=None):
    env = os.environ if env is None else env
    display, runtime = env.get('WAYLAND_DISPLAY'), env.get('XDG_RUNTIME_DIR')
    message = 'Run this from your Wayland desktop session.'
    require(bool(display and runtime) and Path(runtime).is_absolute(), message)
    path = Path(display) if Path(display).is_absolute() else Path(runtime) / display
    try:
        require(stat.S_ISSOCK(path.stat().st_mode), message)
    except OSError as error:
        raise RunFailure(message) from error
    return dict(wayland_display=display, xdg_runtime_dir=runtime, wayland_socket=str(path))


def read_sysfs(path):
    try:
        return path.read_text().strip()
    except OSError:
        return ''


def usable_render_node(node):
    # Match the native Landlock render-node gate; never pass an alias or card node.
    try:
        info = node.lstat()
    except OSError:
        return False
    return (stat.S_ISCHR(info.st_mode) and os.major(info.st_rdev) == 226
            and 128 <= os.minor(info.st_rdev) <= 255
            and str(node) == f'/dev/dri/renderD{os.minor(info.st_rdev)}'
            and os.access(node, os.R_OK | os.W_OK))


def select_render_node(override=None, *, sysfs=Path('/sys/class/drm'), devfs=Path('/dev/dri')):
    message = 'No usable DRM render node. Your user needs read/write access to a GPU render node.'
    if override is not None:
        require(re.fullmatch(r'/dev/dri/renderD(?:12[89]|1[3-9][0-9]|2[0-4][0-9]|25[0-5])', override),
                'Use --render-node /dev/dri/renderDN (not a card node or symlink).')
        candidates = [Path(override)]
    else:
        candidates = [Path('/dev/dri') / entry.name for entry in devfs.glob('renderD*')
                      if re.fullmatch(r'renderD[0-9]{3}', entry.name)]
    candidates = [node for node in candidates if usable_render_node(node)]
    require(candidates, message if override is None else f'{message} Selected: {override}.')
    # Prefer the boot GPU when known, then use stable render-minor order.
    node = min(candidates, key=lambda n: (read_sysfs(sysfs / n.name / 'device/boot_vga') != '1', n.name))
    device = sysfs / node.name / 'device'
    uevent = dict(line.split('=', 1) for line in read_sysfs(device / 'uevent').splitlines() if '=' in line)
    driver = uevent.get('DRIVER') or (device / 'driver').resolve().name
    require(driver != 'driver', f'{message} Cannot identify the driver for {node}.')
    pci_id, pci_slot = uevent.get('PCI_ID'), uevent.get('PCI_SLOT_NAME')
    name = read_sysfs(device / 'label')
    if not name and pci_slot and shutil.which('lspci'):
        try:
            line = capture(['lspci', '-Dnn', '-s', pci_slot], timeout=5).decode(errors='replace').strip()
            if ': ' in line:
                name = line.split(': ', 1)[1]
        except RunFailure:
            pass  # PCI IDs remain available even without a device-name database.
    name = name or (f'PCI GPU [{pci_id}]' if pci_id else uevent.get('OF_FULLNAME') or f'{driver} GPU')
    return dict(node=str(node), driver=driver, name=name, pci_id=pci_id, pci_slot=pci_slot)


def stage_receipt_capacity(seconds, wall_budget=None):
    return grading_receipts.capacity(2 * (seconds + 10) if wall_budget is None else wall_budget)


def receipt_disk_budget(stages, *, desktop_impact_mode=False):
    return sum(grading_receipts.HEADER.size + grading_receipts.RECORD_SIZE * stage_receipt_capacity(
        seconds, None if desktop_impact_mode else SHORT_STAGE_WALL_CAP if name == 'short' else RUN_WALL_CAP)
        for name, seconds in stages if not (desktop_impact_mode and name == 'idle'))


def preflight(root, metadata, results, *, interactive=False, render_node=None,
              stages=(), desktop_impact_mode=False):
    require(os.geteuid() != 0, 'Run this as your normal user, without sudo.')
    require(platform.machine() == 'x86_64', 'This bundle requires x86-64 Linux.')
    session = wayland_session()
    programs = ('pactl',) if interactive else ('pactl', 'ffmpeg', 'ffprobe')
    missing = [name for name in programs if not shutil.which(name)]
    require(not missing, 'Missing programs: ' + ', '.join(missing) + '. Install them before retrying; this script installs nothing.')
    # x86-64 Landlock create_ruleset(NULL, 0, VERSION): query only, no policy changes.
    libc = ctypes.CDLL(None, use_errno=True)
    abi = libc.syscall(444, 0, 0, 1)
    require(abi >= 3, 'Landlock ABI 3 or newer must be enabled. No developmental fallback will run.')
    have_gpu = any(usable_render_node(node) for node in Path('/dev/dri').glob('renderD*'))
    gpu = select_render_node(render_node) if render_node or have_gpu else None
    server = os.environ.get('PULSE_SERVER') or 'unix:' + os.environ.get('XDG_RUNTIME_DIR', '') + '/pulse/native'
    require(server.startswith('unix:/'), 'Use your local PipeWire/Pulse socket, not a remote audio server.')
    pulse_socket = Path(server[5:])
    require(pulse_socket.exists() and stat.S_ISSOCK(pulse_socket.stat().st_mode),
            'Your local PipeWire/Pulse audio socket is unavailable. Run from your logged-in user session.')
    pulse_env = dict(os.environ, PULSE_SERVER=server)
    default_name = capture(['pactl', 'get-default-sink'], env=pulse_env).decode().strip()
    sinks = json.loads(capture(['pactl', '--format=json', 'list', 'sinks'], env=pulse_env))
    cards = json.loads(capture(['pactl', '--format=json', 'list', 'cards'], env=pulse_env))
    sink, audio_output = select_sink(sinks, default_name, cards)
    if metadata.get('acceptance_identity'):
        card = audio_output['card']['alsa_card']
        audio_output['codecs'] = sorted(
            row.removeprefix('Codec: ') for path in Path(f'/proc/asound/card{card}').glob('codec#*')
            for row in path.read_text().splitlines() if row.startswith('Codec: '))
    # Derived from PCM/monitor/mux copies, timing logs and the delivered fixture.
    seconds = 3600 + 2 * 20
    required = seconds * (48000 * 8 * 3 + 100 * 2048 + 60 * 2048) + 2 * (root / 'fixtures/source.mp4').stat().st_size
    required += receipt_disk_budget(stages, desktop_impact_mode=desktop_impact_mode)
    if interactive:
        required = 0  # No recording or long-run disk estimate.
    free = shutil.disk_usage(results).free
    require(free >= required, f'Need about {required / 2**30:.1f} GiB free on the results filesystem; only {free / 2**30:.1f} GiB is free.')
    for name in ('alloy_guest_host', 'alloy_guest_engine', 'alloy_guest_media_consumer'):
        require(os.access(root / 'runtime' / name, os.X_OK), f'Runtime file is not executable: {name}.')
    versions = {}
    if metadata.get('acceptance_identity') and not interactive:
        versions = dict(kernel=list(os.uname()), os=Path('/etc/os-release').read_text(),
                        ffmpeg=capture(['ffmpeg', '-version']).decode(errors='replace'))
    return dict(landlock_abi=abi, gpu=gpu, audio_server=server, sink=sink, audio_output=audio_output,
                 free_bytes=free, estimated_output_bytes=required, configuration=metadata['configuration'],
                 **session, display_route='existing-wayland-session', display_measurements={}, **versions)


def child_pids(parent):
    result, pending = set(), [parent]
    while pending:
        pid = pending.pop()
        for task in (Path('/proc') / str(pid) / 'task').glob('*'):
            try:
                children = (task / 'children').read_text().split()
            except FileNotFoundError:
                continue
            for value in children:
                child = int(value)
                if child not in result:
                    result.add(child)
                    pending.append(child)
    return result


class ScratchTracker:
    def __init__(self, parent, shm=Path('/dev/shm')):
        self.parent, self.shm = parent, shm
        self.before = self.entries()
        self.owned = {}

    def entries(self):
        entries = {}
        for path in self.shm.glob('alloy-guest-*'):
            try:
                info = path.lstat()
                entries[str(path)] = dict(device=info.st_dev, inode=info.st_ino, uid=info.st_uid)
            except FileNotFoundError:
                continue
        return entries

    def observe(self):
        for pid in child_pids(self.parent):
            for fd in (Path('/proc') / str(pid) / 'fd').glob('*'):
                try:
                    target = Path(os.readlink(fd))
                    if target.parent == self.shm and target.name.startswith('alloy-guest-'):
                        info = fd.stat()
                        self.owned[str(target)] = dict(device=info.st_dev, inode=info.st_ino, uid=info.st_uid, observed_pid=pid)
                except (FileNotFoundError, PermissionError):
                    continue

    def finish(self):
        after = self.entries()
        leftovers = []
        for path, identity in after.items():
            owned = self.owned.get(path)
            if owned and (identity['device'], identity['inode']) == (owned['device'], owned['inode']):
                leftovers.append(dict(path=path, attribution='observed in an owned runtime process', **identity))
            elif identity != self.before.get(path) and identity['uid'] == os.getuid():
                # A fast startup failure may exit before its setup FD is observed.
                # Do not claim these belong to us, delete them or silently pass.
                leftovers.append(dict(path=path, attribution='new same-user entry; ownership unproven', **identity))
        return dict(observed_owned=self.owned, leftovers=leftovers, passed=not leftovers,
                    action='No RAM entries are deleted by this script; product cleanup owns its scratch.')


def belongs_to(pid, parent):
    seen = set()
    while pid > 1 and pid not in seen:
        seen.add(pid)
        try:
            text = (Path('/proc') / str(pid) / 'stat').read_text()
        except (FileNotFoundError, PermissionError):
            return False
        pid = int(text[text.rfind(')') + 2:].split()[1])
        if pid == parent:
            return True
    return False


def cleanup_children():
    # main() is a subreaper, so escaped/orphaned owned children return here.
    handles = {}
    start = time.monotonic()
    try:
        while True:
            for pid, handle in list(handles.items()):
                if select.select([handle], [], [], 0)[0]:
                    os.close(handle)
                    del handles[pid]
            while True:
                try:
                    if not os.waitpid(-1, os.WNOHANG)[0]:
                        break
                except ChildProcessError:
                    break
            pending = child_pids(os.getpid())
            if not pending:
                return dict(passed=True, remaining_pids=[])
            for pid in pending:
                if pid not in handles:
                    try:
                        handle = os.pidfd_open(pid)
                        # Pin identity, then establish ancestry before signalling.
                        if not belongs_to(pid, os.getpid()) or select.select([handle], [], [], 0)[0]:
                            os.close(handle)
                            continue
                        handles[pid] = handle
                        signal.pidfd_send_signal(handle, signal.SIGTERM)
                    except ProcessLookupError:
                        continue
                if time.monotonic() - start >= 5:
                    try:
                        signal.pidfd_send_signal(handles[pid], signal.SIGKILL)
                    except ProcessLookupError:
                        pass
            if time.monotonic() - start >= 15:
                return dict(passed=False, remaining_pids=sorted(child_pids(os.getpid())))
            select.select(list(handles.values()), [], [], .05)
    finally:
        for handle in handles.values():
            os.close(handle)


def environment(root, runtime, audio):
    require(root.is_dir() and root == root.resolve(), 'Invalid private runtime directory.')
    env = dict(os.environ)
    for key in ('DISPLAY', 'WAYLAND_SOCKET', 'LD_PRELOAD', 'LD_AUDIT',
                'ALLOY_GUEST_RUNTIME', 'ALLOY_GUEST_BOOTSTRAP', 'ALLOY_GUEST_DEVELOPMENTAL_UNAVAILABLE',
                DIAGNOSTIC_ENV):
        env.pop(key, None)
    for name, leaf in [('HOME', 'home'), ('TMPDIR', 'tmp'), ('XDG_CONFIG_HOME', 'config'),
                       ('XDG_CACHE_HOME', 'cache'), ('XDG_DATA_HOME', 'data'),
                       ('XDG_STATE_HOME', 'state')]:
        path = root / leaf
        path.mkdir(mode=0o700)
        env[name] = str(path)
    # The compositor connection uses the user's original session, not a private
    # runtime directory. These are connection inputs, not disk scratch paths.
    for key, field in [('WAYLAND_DISPLAY', 'wayland_display'), ('XDG_RUNTIME_DIR', 'xdg_runtime_dir')]:
        if field in audio:
            env[key] = audio[field]
    env.update(LD_LIBRARY_PATH=str(runtime), PYTHONDONTWRITEBYTECODE='1',
               LANG='C.UTF-8', LC_ALL='C.UTF-8',
               DBUS_SESSION_BUS_ADDRESS='disabled:', DBUS_SYSTEM_BUS_ADDRESS='disabled:',
               GSETTINGS_BACKEND='memory', GIO_USE_VFS='local', NO_AT_BRIDGE='1',
               MESA_SHADER_CACHE_DISABLE='true', __GL_SHADER_DISK_CACHE='0',
               PULSE_SERVER=audio['audio_server'], PULSE_SINK=audio['sink']['name'])
    return env


class MediaClient:
    def __init__(self, runtime, evidence, env, arguments, scratch, interactive=False, *, pass_fds=(),
                 media_diagnostics=False, receipt_capacity=None):
        self.scratch = scratch
        self.log = (evidence / 'consumer.log').open('xb')
        self.diagnostics = None
        self.diagnostic_records = 0
        self.output = None
        self.receipt_reader = None
        try:
            if receipt_capacity is not None:
                grading_receipts.acquire_word()  # Fail before launching if the live reader cannot run.
                self.receipt_reader = grading_receipts.ReceiptReader(evidence / grading_receipts.NAME)
                arguments = [*arguments, '--grading-receipts', str(receipt_capacity)]
            if media_diagnostics:
                self.diagnostics = (evidence / DIAGNOSTIC_RESULTS).open('xt', encoding='utf-8', buffering=1)
                env = dict(env, **{DIAGNOSTIC_ENV: '1'})
            stream = evidence / 'consumer-stream.log'
            with stream.open('xb') as sink:
                self.output = stream.open('rb', buffering=0)
                self.process = subprocess.Popen([str(runtime / 'alloy_guest_media_consumer'), *arguments],
                    cwd=evidence, env=env, stdin=subprocess.PIPE, stdout=sink, stderr=subprocess.STDOUT,
                    start_new_session=True, pass_fds=pass_fds)
        except BaseException:
            if self.output is not None:
                self.output.close()
            if self.diagnostics:
                self.diagnostics.close()
            self.log.close()
            raise
        self.events, self.buffer = [], b''
        self.last_observation = 0
        self.visibility_warning = None if interactive else LiveWarning(lambda text: print(text, flush=True))
        self.coverage = None if interactive else PresentationCoverage()

    def send(self, command):
        self.process.stdin.write((command + '\n').encode())
        self.process.stdin.flush()

    def ingest_output(self, data):
        if getattr(self, 'receipt_reader', None) is not None:
            self.log.write(data)
            self.log.flush()
            return []
        lines = (self.buffer + data).split(b'\n')
        self.buffer = lines.pop()
        events = []
        for line in lines:
            if line.startswith(DIAGNOSTIC_PREFIX):
                require(self.diagnostics is not None, 'Unexpected media diagnostic without opt-in.')
                record = json.loads(line.removeprefix(DIAGNOSTIC_PREFIX))
                self.diagnostics.write(json.dumps(record, separators=(',', ':')) + '\n')
                self.diagnostic_records += 1
            else:
                self.log.write(line + b'\n')
                if line.startswith(b'GUEST_MEDIA_EVENT '):
                    events.append(json.loads(line.removeprefix(b'GUEST_MEDIA_EVENT ')))
        self.log.flush()
        return events

    def pump(self, timeout=.1, *, allow_output_loss=False):
        if time.monotonic() - self.last_observation >= .5:
            self.scratch.observe()
            self.last_observation = time.monotonic()
        if getattr(self, 'receipt_reader', None) is not None:
            events = self.read_receipts(timeout)
        else:
            events = self.ingest_output(data) if (data := self.read_output(timeout)) else []
        for event in events:
            if event['event'] == 'output-unavailable':
                self.events.append(event)
                if not allow_output_loss:
                    raise OutputUnavailable(event['app_us'], detail=event)
                continue
            require(event['event'] not in ('unavailable', 'invalid-command', 'player-error', 'display-error'),
                    f'Reference app failure: {event}. No weaker mode will be tried.')
            require(event['event'] != 'closed' or event.get('reason') == 'closed',
                    f'Protected guest refused startup or closed unexpectedly: {event}. No weaker mode will be tried.')
            self.events.append(event)
            if self.visibility_warning:
                self.visibility_warning.observe(event)
            if getattr(self, 'coverage', None) is not None:
                self.coverage.observe(event)
        if self.visibility_warning:
            self.visibility_warning.check(time.monotonic_ns() // 1000)

    def read_receipts(self, timeout):
        deadline = time.monotonic() + timeout
        while True:
            # Keep raw diagnostics, but even malformed or contradictory stdout
            # event lines are never inputs to coverage, endpoints or shutdown.
            if data := self.output.read(262144):
                self.ingest_output(data)
            if events := self.receipt_reader.poll():
                return events
            if (status := self.process.poll()) is not None:
                if events := self.receipt_reader.poll():
                    return events
                grading_receipts.validate(self.receipt_reader.path)
                raise RunFailure(f'Reference app stopped (status {status}); see consumer.log.')
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return []
            time.sleep(min(.01, remaining))

    def read_output(self, timeout):
        deadline = time.monotonic() + timeout
        while not (data := self.output.read(262144)):
            status = self.process.poll()
            if status is not None:
                # A child may have flushed its last frames between read and poll.
                data = self.output.read(262144)
                require(bool(data), f'Reference app stopped (status {status}). Protected startup or playback failed; see consumer.log.')
                break
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                break
            time.sleep(min(.01, remaining))
        return data

    def wait(self, kind, predicate=lambda _: True, after=0, timeout=60, *, allow_output_loss=False):
        deadline = time.monotonic() + timeout
        while True:
            for event in self.events[after:]:
                if event['event'] == kind and predicate(event):
                    return event
            require(time.monotonic() < deadline, f'Timed out waiting for {kind}; see consumer.log.')
            self.pump(allow_output_loss=allow_output_loss)

    def command(self, command, event, predicate=lambda _: True):
        after = len(self.events)
        self.send(command)
        return self.wait(event, predicate, after)

    def fixture_click_command(self, x, y):
        geometry = next(event for event in reversed(self.events) if event['event'] == 'configured')
        return f"click {x * geometry['width'] // 1920} {y * geometry['height'] // 1080}"

    def wait_window_configured(self, after):
        window = self.wait('window-configure', after=after)
        return self.wait('configured', lambda item: all(item[key] == window[key]
            for key in ('width', 'height', 'scale')), after=after)

    def finish(self, *, allow_output_loss=False):
        try:
            self.send('quit')
            self.wait('finished', timeout=240, allow_output_loss=allow_output_loss)
        except BrokenPipeError:
            if getattr(self, 'receipt_reader', None) is None:
                raise
            # The process may have already exited, including on exhaustion.
            # Read its final evidence before classifying the close failure.
        status = self.process.wait(timeout=30)
        evidence = None
        if getattr(self, 'receipt_reader', None) is not None:
            evidence = grading_receipts.validate(self.receipt_reader.path)
        require(status == 0, 'Reference app failed during close.')
        return evidence

    def close(self):
        diagnostics = getattr(self, 'diagnostics', None)
        output = getattr(self, 'output', None)
        try:
            if self.process.poll() is None:
                try:
                    self.send('quit')
                except OSError:
                    pass  # stdin may have closed before the process exited.
                try:
                    self.process.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    self.process.kill()
                    self.process.wait(timeout=10)
            if output is not None:
                while data := output.read(262144):
                    self.ingest_output(data)
        finally:
            if output is not None:
                output.close()
            if getattr(self, 'receipt_reader', None) is not None:
                self.receipt_reader.close()
            if getattr(self, 'buffer', b'') and not self.buffer.startswith(DIAGNOSTIC_PREFIX):
                self.log.write(self.buffer)
            self.log.close()
            if diagnostics:
                diagnostics.close()


def check_status(checks):
    if all(value is True for value in checks.values()):
        return 'PASS'
    return 'FAIL' if any(value is False for value in checks.values()) else 'INVALID'


def live_audio_preserved(observed, state):
    submitted = state['playback_source_audio_frames']
    shed = state.get('playback_live_shed_frames', 0)
    return submitted >= 0 and shed >= 0 and observed == state['source_audio_frames'] == submitted + shed


def live_av_passed(live, visibility_valid):
    if not visibility_valid or not live:
        return None
    if any(live.get(key) for key in ('missing_beep_ids', 'missing_flash_ids', 'repeated_beep_ids', 'cue_errors')):
        return False
    av = live['av']
    if not av:
        return None
    if av['max_abs_offset_us'] > 40000:
        return False
    return True if av['pairs'] >= 3 else None


def gate_checks(seconds, state, live, recording, inputs, rates, observed, pts_verified, visibility_valid=True,
                coverage_seconds=None, input_order=None):
    checks = dict(protected_pictures=True, zero_picture_holdback=state['presentation_delay_us'] == 0,
        audio_preserved=live_audio_preserved(observed, state)
            and recording['audio_frames'] == state['source_audio_frames'] + state['timestamp_gap_frames'],
        no_recorder_gaps=state['video_gaps'] == state['audio_gaps'] == 0,
        live_av=live_av_passed(live, visibility_valid),
        live_drift=abs(live['av']['drift_change_us']) <= 20000
            if visibility_valid and live and live['av'] and live['av']['pairs'] >= 3 else None,
        input_order=input_order if visibility_valid else None,
        rates=all(v >= 59 for v in rates.values()) if visibility_valid else None,
        delivery_rate=rates['delivery'] >= 59, recording_rate=rates['recording'] >= 59,
        presentation_rate=rates['presentation'] >= 59 if visibility_valid else None,
        preserved_picture_pts=pts_verified, encoded_and_muxed=state['encoded'] and state['muxed'] and not state['failed'])
    if seconds == 1800:
        checks.update(input_probes=inputs['samples'] >= 100 if visibility_valid and inputs else None,
                      duration=(coverage_seconds if coverage_seconds is not None else
                                live['av']['observed_span_seconds']) >= 1800
                          if visibility_valid and live and live['av'] and live['av']['pairs'] >= 3 else None,
                      recorded_duration=recording['av']['observed_span_seconds'] >= 1800
                          if recording['av'] else None)
    return checks


def monitor_measurement(app, hardware, analyze, *, evidence=None):
    route = (json.loads((app / 'monitor-route.json').read_text()) if evidence is None
             else evidence.one('monitor-route'))
    require(route['mode'] == 'sink-input-on-selected-sink' and
            route['sink_name'] == hardware['sink']['name'] and
            route['sink_index'] == hardware['sink']['index'],
            'Live monitor is not isolated on the selected hardware sink.')
    timing = analyze.rows(app / 'monitor.jsonl') if evidence is None else evidence.tables['monitor-sample']
    if evidence is not None:
        sample = 0
        for row in timing:
            if row.get('first_sample') != sample or type(row.get('frames')) is not int or row['frames'] < 0:
                raise grading_receipts.ReceiptError('Monitor timing grading receipts have an incomplete sample range.')
            sample += row['frames']
        if not timing or sample * 8 != (app / 'monitor.f32').stat().st_size:
            raise grading_receipts.ReceiptError('Monitor timing grading receipts do not account for the captured PCM.')
    require(bool(timing), 'No hardware-clock monitor timing was captured.')
    require(all(all(row[key] == route[key] for key in ('sink_input', 'sink_index', 'monitor_source_index'))
                for row in timing), 'Live monitor route changed during observation.')
    usable = [row for row in timing if row.get('timing_valid', True)]
    return dict(route=route, clock='Pulse sound-card domain; signed latency mapped to app monotonic time',
        invalid_timing_chunks=len(timing)-len(usable),
        missing_monitor_frames=sum(row.get('missing_frames',0) for row in timing),
        reported_latency_us=dict(min=min((row['latency_us'] for row in usable), default=None),
                                 max=max((row['latency_us'] for row in usable), default=None)),
        sink_latency_us=dict(min=min((row['sink_us'] for row in usable), default=None),
                             max=max((row['sink_us'] for row in usable), default=None)),
        chunks=len(timing), frames=sum(row['frames'] for row in timing),
        timing_evidence='app/monitor.jsonl' if evidence is None else grading_receipts.NAME,
        pcm_evidence='app/monitor.f32')


def decode_recorded_ids(recording, log_path):
    command = ['ffmpeg', '-v', 'error', '-nostdin', '-i', str(recording),
               '-map', '0:v:0', '-vf', mux_timing.MARKER_FILTER,
               '-fps_mode', 'passthrough', '-f', 'rawvideo', 'pipe:1']
    with log_path.open('xb') as log:
        try:
            decoded = subprocess.run(command, stdout=subprocess.PIPE, stderr=log, timeout=1800)
        except subprocess.TimeoutExpired as error:
            raise RunFailure('Recording picture decode timed out; see ' + str(log_path)) from error
    pixels = decoded.stdout
    require(decoded.returncode == 0 and len(pixels) % 256 == 0,
            'The recording picture decode did not complete; see ' + str(log_path))
    return [mux_timing.marker_id(pixels[i:i + 256]) for i in range(0, len(pixels), 256)]


def invalid_receipts(seconds, error):
    return dict(seconds=seconds, status='INVALID', passed=False, receipt_error=str(error), invalid_reason=str(error),
                checks=dict(audio_preserved=None))


def receipt_frame_total(rows, kind, key):
    total = 0
    for row in rows:
        count = row.get(key)
        if type(count) is not int or count < 0:
            raise grading_receipts.ReceiptError(f'Invalid {key} in {kind} grading receipt.')
        total += count
    return total


def assessment(root, events, seconds, analyze, visibility, collection=None, *, evidence=None):
    # events was formerly sourced from stdout. Only the complete file counts.
    try:
        if evidence is None:
            evidence = grading_receipts.validate(root / grading_receipts.NAME)
        state = evidence.one('player-result')
        events = evidence.events
        supplied = evidence.tables['recorded-picture']
        pcm = [v for v in events if v['event'] == 'pcm']
        if not pcm:
            raise grading_receipts.ReceiptError('PCM grading receipts are missing.')
        if len(supplied) != state['video_frames']:
            raise grading_receipts.ReceiptError('Encoded-picture grading receipt count is incomplete.')
        for kind, key, total in (('pcm-submission', 'source_frames', 'playback_source_audio_frames'),
                                 ('playback-shed', 'shed_frames', 'playback_live_shed_frames')):
            if receipt_frame_total(evidence.tables[kind], kind, key) != state.get(total, 0):
                raise grading_receipts.ReceiptError(f'{kind} grading receipts do not match the player total.')
        observed = receipt_frame_total(pcm, 'pcm', 'frames')
    except grading_receipts.ReceiptError as error:
        return invalid_receipts(seconds, error)
    app = root / 'app'
    valid_intervals = collection['valid_intervals'] if collection else None
    valid = bool(valid_intervals) if collection else visibility['valid']
    pictures = evidence.tables['presented-picture']
    identity_missing_app_us = [row['app_us'] for row in pictures if not analyze.has_picture_identity(row)]
    references = analyze.presentation_references(pictures) if pictures else dict(passed=None, presentations=0,
        early_presentations=None, scope='No actual presentation feedback; reference gate unavailable, not passed.')
    # Preserve all raw data. Never grade visibility-invalid live observations or
    # shorten their duration, while still checking independent recorder results.
    audio_invalid = analyze.audio_invalid_intervals(app, collection['end_app_us'],
        observations=evidence.tables['audio-observation']) if collection else []
    av_intervals = [part for start, end in valid_intervals for part in complement(start, end, audio_invalid)] if collection else None
    live = analyze.presentation(app, valid_intervals=av_intervals,
                                numbered_cues=True, allow_partial=True, evidence=evidence) if valid else None
    recording = analyze.recording(app, numbered_cues=True, allow_partial=True)
    from guest_test_support.media.endpoints import export
    # Input never had an A/V/source-rate warmup exclusion.
    input_intervals = collection['input_valid_intervals'] if collection else (
        [(-float('inf'), float('inf'))] if valid else [])
    endpoints = export(events, app, input_intervals,
                       observation_end_app_us=collection['end_app_us'] if collection else None)
    inputs = endpoints['valid_presentation'] if endpoints['valid_presentation']['samples'] else None
    first, last = 5 * 60, (5 + seconds) * 60
    rate_seconds = seconds
    if collection:
        last = max(v['number'] for v in events if v['event'] == 'frame' and v['numbered'])
        rate_seconds = max(0, (last - first) / 60)
    delivered = {v['number'] for v in events if v['event'] == 'frame' and v['numbered']
                 and first <= v['number'] < last}
    presented = {v['number'] for v in filter(analyze.has_picture_identity, pictures)
                  if v['numbered'] and first <= v['number'] < last and
                  (valid_intervals is None or contains(valid_intervals, v['app_us']))}
    decoded_ids = decode_recorded_ids(app / 'recording.mkv', root / 'rate-decode.log')
    require(max((number for number in decoded_ids if number is not None), default=0) >= last,
            'The recording does not cover the complete source window.')
    recorded = {number for number in decoded_ids if number is not None and first <= number < last}
    rates = {name: len(values) / (collection['valid_seconds'] if collection and name == 'presentation' else rate_seconds)
             if (collection['valid_seconds'] if collection and name == 'presentation' else rate_seconds) > 0 else 0
             for name, values in [('delivery', delivered), ('presentation', presented), ('recording', recorded)]}
    timing = json.loads(capture(['ffprobe', '-v', 'error', '-select_streams', 'v:0', '-show_frames',
        '-show_entries', 'stream=time_base:frame=pts', '-of', 'json', str(app / 'recording.mkv')], timeout=1800))
    encoder = json.loads(capture(['ffprobe', '-v', 'error', '-select_streams', 'v:0',
        '-show_entries', 'stream=time_base', '-of', 'json', str(app / 'video.mkv')]))
    require(len(decoded_ids) == recording['decoded_frames'] == state['video_frames'],
            'Recording picture count changed during encoding/muxing.')
    pts_error = mux_timing.check_frames(decoded_ids, supplied, timing, encoder['streams'][0]['time_base'],
                                        state['video_base_us'], state['audio_admission_base_us'])
    checks = gate_checks(seconds, state, live, recording, inputs, rates, observed, True, valid,
                         coverage_seconds=collection['valid_seconds'] if collection else None,
                         input_order=False if endpoints['valid_order_failed'] else
                         True if inputs else None)
    if collection and collection.get('output_unavailable'):
        checks['audio_preserved'] = None
    checks['recording_audio_preserved'] = observed == state['source_audio_frames'] and \
        recording['audio_frames'] == state['source_audio_frames'] + state['timestamp_gap_frames']
    checks['source_reference_not_early'] = references['passed']
    # The recording stamps app admission, not when pictures and sound reach the user.
    return dict(seconds=seconds, checks=checks, passed=check_status(checks) == 'PASS', rates=rates,
                 app=state, live_av=live['av'] if live else None,
                 live_av_cues={key: value for key, value in live.items() if key != 'av'} if live else None,
                 recorded_av=recording['av'], recorded_av_error=recording.get('error'),
                 recorded_av_legacy=recording.get('legacy'), input=inputs,
                 input_endpoints=endpoints, audio_invalid_intervals=audio_invalid,
                 identity_missing_count=len(identity_missing_app_us), identity_missing_app_us=identity_missing_app_us,
                status=check_status(checks),
                max_picture_pts_error_us=pts_error, source_reference_presentation=references)


class FixtureServer(http.server.ThreadingHTTPServer):
    def __init__(self, address, handler, error_path):
        self.error_path = error_path
        self.error_lock = threading.Lock()
        super().__init__(address, handler)

    def log_error(self, message):
        with self.error_lock, self.error_path.open('a') as log:
            log.write(message + '\n')

    def handle_error(self, request, client_address):
        # Browsers cancel speculative/range requests on navigation and close.
        # Unexpected handler failures remain diagnosable, never on the terminal.
        error = sys.exc_info()[1]
        if not isinstance(error, (ConnectionResetError, BrokenPipeError)):
            self.log_error(''.join(traceback.format_exception(*sys.exc_info())))


def picture_arguments(hardware):
    gpu = hardware.get('gpu')
    return ['--gpu-adapter', gpu['node']] if gpu else []


def verify_picture_mode(prepared, hardware):
    gpu = hardware.get('gpu')
    require(prepared['protection'] == 'data-writes-denied' and prepared['media'] and
            prepared.get('gpu_pictures') is bool(gpu),
            'Requested protected media is unavailable. No weaker mode will be tried.')
    if not gpu:
        print('No usable render node. Using protected shared memory.', flush=True)
        return
    limits = json.loads(prepared['limits'])
    node = gpu['node']
    require(limits.get('requested_render_node') == node and
            limits.get('render_device_exception', '').startswith(node + ' WRITE_FILE;'),
            f'The protected launch did not report the selected render grant: {node}.')
    print(f'Requiring protected DMA-BUF pictures on {node}.', flush=True)


def wait_for_picture(client, hardware, predicate, *, after):
    gpu = bool(hardware.get('gpu'))
    return client.wait('frame', lambda v: v['gpu'] is gpu and predicate(v), after=after)


@contextmanager
def ignore_interrupt_during_cleanup():
    previous = signal.signal(signal.SIGINT, signal.SIG_IGN)
    try:
        yield
    finally:
        signal.signal(signal.SIGINT, previous)


def interactive_session(bundle, results, url, native_timing, session, render_node=None, media_diagnostics=False):
    default_page = not url
    summary = dict(mode='interactive', timing='measured' if default_page else 'next-frame-estimate',
                   clicks=0, samples=0, last_click_ms=None, ended='startup')
    scratch = ScratchTracker(os.getpid())
    client = server = server_thread = None
    status = 0
    try:
        metadata = verify_bundle(bundle)
        if media_diagnostics:
            require(is_diagnostic_bundle(metadata), '--media-diagnostics requires the Verify diagnostic bundle.')
            summary['media_diagnostics'] = dict(path=DIAGNOSTIC_RESULTS, records=0)
        if default_page:
            require(any(line.split('  ', 1)[1] == 'fixtures/interactive.html'
                        for line in (bundle / 'SHA256SUMS').read_text().splitlines()),
                    'Refresh the bundle to get the built-in click page.')
        require(all(ord(c) >= 32 and ord(c) != 127 for c in url), 'The URL contains a control character.')
        require(ctypes.CDLL(None, use_errno=True).prctl(36, 1, 0, 0, 0) == 0,
                'Cannot establish owned-child cleanup.')
        with tempfile.TemporaryDirectory(prefix='interactive-', dir=results) as temporary:
            runtime = bundle / 'runtime'
            # Give the audio query and reference app private writable paths.
            control = Path(temporary) / 'control'
            control.mkdir(mode=0o700)
            server_address = os.environ.get('PULSE_SERVER') or 'unix:' + session['xdg_runtime_dir'] + '/pulse/native'
            private = environment(control, runtime, dict(audio_server=server_address, sink=dict(name=''), **session))
            original = {k: os.environ.get(k) for k in ('HOME', 'TMPDIR', 'XDG_CONFIG_HOME', 'PULSE_SERVER')}
            try:
                os.environ.update({key: private[key] for key in original})
                hardware = preflight(bundle, metadata, results, interactive=True, render_node=render_node)
            finally:
                for key, value in original.items():
                    if value is None:
                        os.environ.pop(key, None)
                    else:
                        os.environ[key] = value
            save(results / 'hardware.json', hardware)
            summary['gpu'] = hardware['gpu']
            app_root = Path(temporary) / 'private'
            app_root.mkdir(mode=0o700)
            env = environment(app_root, runtime, hardware)
            if default_page:
                page = (bundle / 'fixtures/interactive.html').read_bytes()

                class Page(http.server.BaseHTTPRequestHandler):
                    def do_GET(self):
                        if self.path != '/interactive.html':
                            self.send_error(404)
                            return
                        self.send_response(200)
                        self.send_header('Content-Type', 'text/html; charset=utf-8')
                        self.send_header('Content-Length', str(len(page)))
                        self.end_headers()
                        self.wfile.write(page)

                    def log_message(self, *_):
                        pass

                server = FixtureServer(('127.0.0.1', 0), Page, results / 'fixture-errors.log')
                server_thread = threading.Thread(target=server.serve_forever, daemon=True)
                server_thread.start()
                url = f'http://127.0.0.1:{server.server_port}/interactive.html'
            arguments = ['--wayland-window'] + picture_arguments(hardware)
            if native_timing:
                arguments += ['--native-frame-timing']
            client = MediaClient(runtime, results, env, arguments, scratch, interactive=True,
                                 media_diagnostics=media_diagnostics)
            try:
                prepared = client.wait('prepared')
                verify_picture_mode(prepared, hardware)
                client.wait('configured', lambda v: v['generation'] >= 2)
                client.wait('audio-state', lambda v: v['state'] == 'configured')
                client.wait('clock', lambda v: v['generation'] > 0)
                client.command(f'interactive {"local" if default_page else "url"} {Path(temporary).name}/app',
                               'interactive-ready', lambda v: v['ok'])
                verify_audio_route(client.process.pid, hardware)
                client.command('navigate ' + url, 'navigate-queued', lambda v: v['ok'])
                # Interactive mode does not emit the recording probe's frame receipts.
                client.wait('window-created')
                print('Click, type or scroll in the Alloy window. Close it when you are done.', flush=True)
                next_sync = time.monotonic() + 1
                finished = False
                while not finished:
                    for event in client.events:
                        if event['event'] == 'click-started':
                            summary['clicks'] += 1
                            summary['last_click_ms'] = None
                        elif event['event'] == 'click-timing':
                            summary['samples'] += 1
                            summary['last_click_ms'] = event['microseconds'] / 1000
                        elif event['event'] == 'window-closed':
                            finished = True
                    client.events.clear()
                    if not finished:
                        client.pump()
                        if time.monotonic() >= next_sync:
                            client.send('clock')
                            next_sync = time.monotonic() + 1
                client.finish()
                summary['ended'] = 'window closed'
            finally:
                try:
                    client.close()
                finally:
                    if media_diagnostics:
                        summary['media_diagnostics']['records'] = client.diagnostic_records
                    client = None
    except KeyboardInterrupt:
        summary['ended'] = 'interrupted'
        status = 130
    except Exception as error:
        summary.update(ended='stopped', error=str(error))
        print(str(error), flush=True)
        status = 1
    finally:
        with ignore_interrupt_during_cleanup():
            try:
                if client:
                    client.close()
                if server:
                    if server_thread and server_thread.is_alive():
                        server.shutdown()
                        server_thread.join()
                    server.server_close()
                processes, ram = cleanup_children(), scratch.finish()
                summary.update(remaining_pids=processes['remaining_pids'], ram_leftovers=ram['leftovers'])
                if processes['remaining_pids'] or ram['leftovers']:
                    print('See the summary for remaining processes or RAM scratch.', flush=True)
                    status = status or 1
            finally:
                save(results / 'summary.json', summary)
        print('Summary: ' + str(results / 'summary.json'), flush=True)
    return status


SHORT_STAGE_WALL_CAP = 140
RUN_WALL_CAP = 3600


def probe_interval(index):
    # Diagnostic only: spread source/display phases without overlapping responses.
    return .413 + ((index * 37) % 97) / 1000


def short_probe_limit():
    # Probe 1 may be sent immediately. This is only an upper bound: real
    # startup, response and visibility delays reduce the available time.
    elapsed, count = 0, 0
    while elapsed < SHORT_STAGE_WALL_CAP:
        count += 1
        elapsed += probe_interval(count)
    return count


def desktop_isolation_inputs(stack, hardware, env, directory):
    from guest_test_support.desktop_isolation import DesktopIsolation

    require(hardware.get('gpu'), 'Desktop isolation proof requires a selected render node.')
    root = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix='ark-iso-', dir=directory)))
    isolation = stack.enter_context(DesktopIsolation())
    display = Path(hardware['xdg_runtime_dir']) / hardware['wayland_display']
    poison, fds = isolation.poison(root, wayland=str(display))
    return isolation, dict(env, **poison), fds


def run_desktop_probe(bundle, root, env, seconds, client):
    path = root / 'probe.jsonl'
    with path.open('xb') as log, (root / 'probe-stderr.log').open('xb') as errors:
        process = subprocess.Popen([str(bundle / 'runtime' / desktop_impact.PROBE), str(seconds)],
            stdin=subprocess.DEVNULL, stdout=log, stderr=errors, env=env, start_new_session=True)
        try:
            start = wall_time()
            deadline = start + seconds + 15
            sync, click = start, start + 5
            while process.poll() is None:
                now = wall_time()
                require(now < deadline, 'Desktop probe timed out; see probe-stderr.log.')
                if client is None:
                    time.sleep(.05)
                    continue
                if now >= sync:
                    client.send('clock')
                    sync = now + 1
                if now >= click:
                    # Same fixture action and cadence in both load phases.
                    # This diagnostic does not grade the click response.
                    client.send(client.fixture_click_command(104, 48))
                    click = now + 5
                client.pump(.05)
            require(process.returncode == 0, 'Desktop probe failed; see probe-stderr.log.')
        finally:
            with ignore_interrupt_during_cleanup():
                if process.poll() is None:
                    process.kill()
                    process.wait(timeout=10)
    return desktop_impact.read_receipt(path)


def load_geometry(events, probe):
    def size(event):
        return [event['width'], event['height'], event['scale']]

    initial = None
    sizes = []
    for event in events:
        if event['event'] != 'window-configure':
            continue
        at = event['app_us'] * 1000
        if at < probe['start_mono_ns']:
            initial = size(event)
        elif at < probe['end_mono_ns']:
            sizes.append(size(event))
    return [list(value) for value in dict.fromkeys(tuple(value) for value in [initial, *sizes] if value)]


def run_desktop_impact(bundle, results, seconds, hardware, analyze, stages):
    require(os.access(bundle / 'runtime' / desktop_impact.PROBE, os.X_OK), 'Desktop probe is not executable.')
    for name in desktop_impact.PHASES:
        print(f'Desktop impact: {name}, {seconds} measured seconds.', flush=True)
        stages[name] = run_stage(bundle, results, name, seconds, hardware, analyze, desktop_impact_mode=True)
        if not stages[name]['passed']:
            break


def print_desktop_impact(stages, issues):
    for name, result in stages.items():
        if 'desktop_impact' not in result:
            continue
        probe = result['desktop_impact']
        rate = probe['missed_refreshes_per_minute']
        missed = 'unavailable' if rate is None else f'{rate:.2f}'
        latency = probe['commit_to_present']
        p95 = f"{latency['p95_ns'] / 1e6:.2f} ms" if latency['samples'] else 'unavailable'
        print(f'{name}: {missed} missed refreshes/min ({probe["sequence_pairs"]} hardware pairs), '
              f'commit-to-present p95 {p95} ({latency["samples"]} samples).', flush=True)
    for issue in issues:
        print('Not comparable: ' + issue, flush=True)
    print('DESKTOP DIAGNOSTIC ONLY - sustained acceptance was not run.', flush=True)


def wait_for_desktop_picture(client, title, after, *, presented):
    # The SDK title and frame-arrival receipts carry no app clock. Use the
    # ordered event stream so a picture from before playback cannot qualify.
    playing = client.events.index(title, after) + 1
    kind = 'presentation-feedback' if presented else 'frame-arrival'
    return client.wait(kind, lambda event: event['document'] == title['document'] and
                       (not presented or event.get('source_update')), after=playing)


def run_stage(bundle, results, name, seconds, hardware, analyze, wall_deadline=None, input_probes=0,
              native_frame_timing=False, *, desktop_isolation_dir=None, desktop_impact_mode=False):
    root = results / name
    root.mkdir()
    scratch = ScratchTracker(os.getpid())
    client = server = None
    temporary = None
    result = dict(passed=False, seconds=seconds, gpu=hardware.get('gpu'),
                  scope='Protected pictures, real ALSA output and app-only Wayland window; DMA-BUF required when a render node is available')
    receipts = []
    isolation_stack = ExitStack()
    isolation = owned = None
    try:
        temporary = Path(tempfile.mkdtemp(prefix='private-', dir=root))
        env = environment(temporary, bundle / 'runtime', hardware)
        fds = ()
        if desktop_isolation_dir is not None:
            isolation, env, fds = desktop_isolation_inputs(isolation_stack, hardware, env, desktop_isolation_dir)
        if desktop_impact_mode:
            result['scope'] = 'Desktop impact diagnostic, not media acceptance'
            if name == 'idle':
                result['desktop_impact'] = run_desktop_probe(bundle, root, env, seconds, None)
                result['passed'] = True
                return result
        display_only = desktop_impact_mode and name == 'display-only'
        wall_budget = (wall_deadline - wall_time()) if wall_deadline is not None else None

        class Handler(http.server.SimpleHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def log_error(self, format, *args):
                self.server.log_error(format % args)

            def do_POST(self):
                if self.path != '/source-report':
                    self.send_error(404)
                    return
                size = int(self.headers['Content-Length'])
                value = json.loads(self.rfile.read(size))
                value['app_receive_monotonic_ns'] = time.monotonic_ns()
                receipts.append(value)
                self.send_response(204)
                self.end_headers()

        server = FixtureServer(('127.0.0.1', 0), functools.partial(Handler, directory=str(bundle / 'fixtures')),
                               root / 'fixture-errors.log')
        threading.Thread(target=server.serve_forever, daemon=True).start()
        client = MediaClient(bundle / 'runtime', root, env,
            ['--wayland-window'] + picture_arguments(hardware) +
            (['--display-only'] if display_only else []) +
            (['--native-frame-timing'] if native_frame_timing else []), scratch, pass_fds=fds,
            receipt_capacity=stage_receipt_capacity(seconds, wall_budget))
        if isolation:
            isolation.check_app(client.process.pid)
            isolation.check_listeners()
        coverage = PresentationCoverage()
        client.coverage = coverage
        prepared = client.wait('prepared')
        verify_picture_mode(prepared, hardware)
        result['prepared'] = prepared
        client.wait('configured', lambda v: v['generation'] >= 2)
        client.wait('audio-state', lambda v: v['state'] == 'configured')
        client.wait('clock', lambda v: v['generation'] > 0)
        # The native command reads a single path token; cwd is this stage's results directory.
        window_after = len(client.events)
        if display_only:
            client.command('play-display app 0', 'display-ready', lambda v: v['ok'])
        else:
            client.command('record app 0', 'recording', lambda v: v['ok'])
        client.wait_window_configured(window_after)
        after = len(client.events)
        client.send(f'navigate http://127.0.0.1:{server.server_port}/player.html')
        client.wait('load', lambda v: v['status'] == 200)
        client.command(client.fixture_click_command(960, 540), 'click-queued')
        title = client.wait('title', lambda v: v['title'] == 'M4_MEDIA_PLAYING',
                            after=after if desktop_impact_mode else 0)
        if display_only:
            wait_for_desktop_picture(client, title, after, presented=False)
        else:
            picture = wait_for_picture(client, hardware, lambda v: v['numbered'], after=after)
        if isolation:
            owned = isolation.check_guest(client.process.pid, (bundle / 'runtime').resolve(), require_gpu=True)
        client.wait('pcm', lambda v: v['peak'] > .1)
        verify_audio_route(client.process.pid, hardware)
        if desktop_impact_mode:
            wait_for_desktop_picture(client, title, after, presented=True)
            result['desktop_impact'] = run_desktop_probe(bundle, root, env, seconds, client)
            probe = result['desktop_impact']
            result['load_geometry'] = load_geometry(client.events, probe)
            result['load_outputs'] = sorted({event['output'] for event in client.events
                if event['event'] == 'presentation-feedback' and event.get('source_update') and
                probe['start_mono_ns'] <= event['app_us'] * 1000 < probe['end_mono_ns']})
            verify_audio_route(client.process.pid, hardware)
            client.finish()
            result['passed'] = True
            return result
        start = sync = click = time.monotonic()
        from guest_test_support.media.endpoints import Probe
        probes_sent = 0
        pending = None
        if input_probes:
            click += 5
        wall_start = wall_time()
        start_app_us = time.monotonic_ns() // 1000
        grade_start = start_app_us + 5000000
        deadline = wall_deadline if wall_deadline is not None else wall_start + 2 * (seconds + 10)
        next_route_check = start + 60
        next_report = start + 60
        output_unavailable = None
        target = seconds + 5 if seconds else 0
        try:
            while wall_time() < deadline:
                collecting = coverage.seconds(grade_start, time.monotonic_ns() // 1000) < target
                if not collecting and pending is None:
                    break
                now = time.monotonic()
                if now >= sync:
                    client.send('clock')
                    sync = now + 1
                if collecting and pending is None and now >= click and (not input_probes or probes_sent < input_probes):
                    probes_sent += 1
                    pending = Probe(client, probes_sent)
                    click = now + (probe_interval(probes_sent) if input_probes else 5)
                if now >= next_report:
                    minutes = coverage.seconds(grade_start, time.monotonic_ns() // 1000) / 60
                    print(f'{name}: {minutes:.2f} / {seconds / 60:.0f} valid minutes; '
                          f'{(wall_time() - wall_start) / 60:.1f} wall minutes. Recording continues.', flush=True)
                    next_report += 60
                if now >= next_route_check:
                    verify_audio_route(client.process.pid, hardware)
                    next_route_check = now + 60
                client.pump(.05)
                if pending and pending.complete(client.events):
                    pending = None
        except OutputUnavailable as error:
            output_unavailable = dict(message=str(error), app_us=error.app_us, detail=error.detail)
            print(str(error), flush=True)
        end_app_us = time.monotonic_ns() // 1000
        collection = dict(start_app_us=start_app_us, end_app_us=end_app_us, warmup_end_app_us=grade_start,
            valid_intervals=coverage.intervals(grade_start, end_app_us),
            input_valid_intervals=coverage.intervals(start_app_us, end_app_us),
            valid_seconds=coverage.seconds(grade_start, end_app_us, confirmed=False),
            wall_seconds=wall_time() - wall_start, requested_valid_seconds=seconds,
            cap_reached=wall_time() >= deadline, output_unavailable=output_unavailable)
        result['collection'] = collection
        if input_probes:
            result['input_diagnostic'] = dict(requested_probes=input_probes, sent_probes=probes_sent,
                schedule='5-second startup, then 413-509 ms phase-spreading intervals',
                scope='Diagnostic short; normal 5-second acceptance cadence unchanged')
        if collection['cap_reached'] and collection['valid_seconds'] < seconds:
            result['coverage_message'] = 'insufficient valid coverage'
            print(f'insufficient valid coverage: {collection["valid_seconds"] / 60:.2f} valid minutes; '
                  'invalid intervals retained in result.json.', flush=True)
        # A route check can detect loss before the native receipt arrives. Keep
        # draining on quit so the recorder can close and the evidence is graded.
        evidence = client.finish(allow_output_loss=True) if output_unavailable is not None else client.finish()
        if isolation:
            owned.exited()
            isolation.check_listeners()
            result['desktop_isolation'] = dict(app_pid=client.process.pid, roles=owned.members, picture=picture)
        scratch.observe()
        from guest_test_support.media import visibility
        display = visibility.inspect([event for event in evidence.events if event['event'] in grading_receipts.DISPLAY])
        result['visibility'] = display
        audio_measurement = monitor_measurement(root / 'app', hardware, analyze, evidence=evidence)
        result['live_audio_monitor'] = audio_measurement
        hardware.setdefault('audio_measurements', {})[name] = audio_measurement
        hardware.setdefault('display_measurements', {})[name] = dict(display, evidence=f'{name}/{grading_receipts.NAME}')
        save(results / 'hardware.json', hardware)
        result.update(assessment(root, evidence.events, seconds, analyze, display, collection, evidence=evidence))
        if input_probes and 'receipt_error' not in result:
            result['checks']['diagnostic_input_population'] = bool(
                result['input_endpoints']['valid_presentation']['samples'] >= input_probes)
            result['status'] = check_status(result['checks'])
            result['passed'] = result['status'] == 'PASS'
        if collection['valid_seconds'] < seconds or output_unavailable:
            result['passed'] = False
            if result.get('status') == 'PASS':
                result['status'] = 'INVALID'
    except KeyboardInterrupt:
        result['error'] = 'Stopped with Ctrl-C.'
        raise
    except grading_receipts.ReceiptError as error:
        result.update(invalid_receipts(seconds, error))
        print(f'{name}: INVALID - {error}', flush=True)
    except Exception as error:
        result['error'] = str(error)
        print(f'{name}: FAIL - {error}', flush=True)
    finally:
        with ignore_interrupt_during_cleanup():
            cleanup_errors = []
            def attempt(label, callback):
                try:
                    return callback()
                except Exception as error:
                    cleanup_errors.append(label + ': ' + str(error))
                    return None
            attempt('Observe owned scratch', scratch.observe)
            if client:
                attempt('Close reference app', client.close)
            attempt('Close desktop isolation observers', isolation_stack.close)
            if server:
                attempt('Stop fixture server', server.shutdown)
                attempt('Close fixture server', server.server_close)
            processes = attempt('Reap owned processes', cleanup_children) or dict(passed=False, remaining_pids=[])
            # RAM inspection still runs even if any process-cleanup operation failed.
            check = attempt('Inspect remaining RAM scratch', scratch.finish) or dict(passed=False, leftovers=[])
            if temporary:
                attempt('Remove owned app temporary directory', lambda: shutil.rmtree(temporary))
            result['scratch_cleanup'] = check
            result['process_cleanup'] = processes
            result['cleanup_errors'] = cleanup_errors
            if 'visibility' not in result and (root / 'app/display.jsonl').exists():
                def retain_display():
                    from guest_test_support.media import visibility
                    events = [json.loads(line) for line in (root / 'app/display.jsonl').read_text().splitlines() if line]
                    result['visibility'] = visibility.inspect(events, observation_end_app_us=time.monotonic_ns() // 1000)
                    hardware.setdefault('display_measurements', {})[name] = dict(result['visibility'], evidence=f'{name}/app/display.jsonl')
                    save(results / 'hardware.json', hardware)
                attempt('Retain display feedback', retain_display)
            cleanup_ok = check['passed'] and processes['passed'] and not cleanup_errors
            result['passed'] = bool(result['passed'] and cleanup_ok)
            if 'error' in result or not cleanup_ok:
                result['status'] = 'FAIL'
            elif 'receipt_error' in result:
                result['status'] = 'INVALID'
            else:
                result.setdefault('status', 'PASS' if result['passed'] else 'FAIL')
            if not processes['passed']:
                print('FAIL - owned processes remain: ' + str(processes['remaining_pids']), flush=True)
            if check['leftovers']:
                print('FAIL - RAM scratch remains; nothing was deleted:', flush=True)
                for entry in check['leftovers']:
                    print('  ' + entry['path'] + ' (' + entry['attribution'] + ')', flush=True)
            for error in cleanup_errors:
                print('FAIL - cleanup: ' + error, flush=True)
            save(root / 'source-receipts.json', receipts)
            save(root / 'result.json', result)
    return result


def print_table(stages, passed, status=None):
    print('\nCheck                         Result')
    print('----------------------------  ------')
    print(f'{"Overall":28}  {status or ("PASS" if passed else "FAIL")}')
    for name, result in stages.items():
        print(f'{name:28}  {result.get("status", "PASS" if result["passed"] else "FAIL")}')
        collection = result.get('collection')
        if collection:
            print(f'  Valid presentation minutes    {collection["valid_seconds"] / 60:.2f}; '
                  f'wall minutes {collection["wall_seconds"] / 60:.2f}')
            if result.get('coverage_message'):
                print('  ' + result['coverage_message'])
        if result.get('input_endpoints'):
            for key in ('raw_commit', 'raw_presentation', 'valid_presentation'):
                metric = result['input_endpoints'][key]
                if metric['samples']:
                    print(f'  {key}: p95 {metric["p95_us"] / 1000:.2f} ms, '
                          f'max {metric["max_us"] / 1000:.2f} ms ({metric["samples"]} probes; report only)')
        for check, passed in result.get('checks', {}).items():
            if not passed:
                print(f'  {check:26}  {"INVALID" if passed is None else "FAIL"}')
        if result.get('receipt_error'):
            print('  ' + result['receipt_error'])
        if result.get('visibility', {}).get('status') == 'INVALID':
            print('  Window visibility/timing      INVALID intervals excluded; valid intervals graded')
            intervals = result['visibility']['invalid_intervals']
            for start, end in merged((row['start_app_us'], row['end_app_us']) for row in intervals):
                print('    INVALID ' + local_app_time(start) + ' to ' + local_app_time(end))
        missed = result.get('visibility', {}).get('missed_frames')
        if missed:
            print('  Missed refreshes (short gaps): callback estimate '
                  f'{missed["estimated_callback_refreshes_missed"]}, '
                  f'presentation {missed["presentation_refreshes_missed"]}')
        if not result.get('scratch_cleanup', {}).get('passed', False):
            print('  RAM scratch cleanup          FAIL')


def state_directory(bundle, env=None):
    if env is None:
        env = os.environ
        home = Path.home()
    else:
        home = Path(env['HOME'] if 'HOME' in env else pwd.getpwuid(os.getuid()).pw_dir)
    state = Path(env.get('XDG_STATE_HOME', ''))
    if not state.is_absolute():
        state = home / '.local/state'
    root = state / 'alloy-guest-test'
    protected = (bundle.resolve(), (home / 'Builds').resolve())
    for path in (root, root / 'results', root / '.run.lock'):
        require(not any(path.resolve().is_relative_to(parent) for parent in protected),
                'Set XDG_STATE_HOME to a directory outside the bundle and ~/Builds.')
    return root


def results_directory(state):
    return (state / 'results').resolve()


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bundle', type=Path, required=True)
    parser.add_argument('--native-frame-timing', action='store_true', help='Opt in to copied native presentation timing feedback.')
    parser.add_argument('--media-diagnostics', action='store_true',
                        help='With the Verify bundle and --interactive, save selected guest media pipeline events.')
    parser.add_argument('--render-node', metavar='/dev/dri/renderDN', help='Require this render node instead of auto-selecting an available one.')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--dry-run', action='store_true', help='Verify files and show the plan; never probe hardware or launch programs.')
    mode.add_argument('--cleanup', action='store_true', help='Remove only the delivered runtime; keep results and all RAM entries.')
    mode.add_argument('--short-only', action='store_true', help='Run only the 60-second short check; not full acceptance.')
    mode.add_argument('--desktop-isolation', action='store_true',
                      help='Developer short check: require DMA-BUF, a short disk-backed TMPDIR, and sudo -n for observation only.')
    mode.add_argument('--desktop-impact', type=int, metavar='SECONDS',
                      help='Measure desktop presentation for SECONDS each: idle, Alloy without recording, full test.')
    mode.add_argument('--interactive', nargs='?', const='', metavar='URL',
                      help='Try real input in a protected window; no automated checks or recording.')
    mode.add_argument('--input-probes', type=int, metavar='N',
                      help='Diagnostic short with N phase-spread input probes; not sustained acceptance.')
    args = parser.parse_args(argv)
    if args.media_diagnostics and args.interactive is None:
        parser.error('--media-diagnostics requires --interactive.')
    if args.desktop_impact is not None and (args.desktop_impact <= 0 or args.native_frame_timing):
        parser.error('--desktop-impact requires positive seconds and the default native frame timing.')
    if args.input_probes is not None:
        require(args.input_probes >= 100, 'The click-to-screen diagnostic needs at least 100 probes.')
        limit = short_probe_limit()
        require(args.input_probes <= limit, f'The short diagnostic can fit at most {limit} probes.')
    diagnostic_short = args.short_only or args.desktop_isolation or args.input_probes is not None
    impact = args.desktop_impact is not None
    requested_stages = ([(name, args.desktop_impact) for name in desktop_impact.PHASES] if impact else
                        [('short', 60)] if diagnostic_short else [('short', 60), ('sustained', 1800)])
    bundle = args.bundle.absolute()
    require(bundle == bundle.resolve(), 'The bundle path must not be a symlink.')
    if args.media_diagnostics:
        require(is_diagnostic_bundle(verify_bundle(bundle)), '--media-diagnostics requires the Verify diagnostic bundle.')
    if args.dry_run:
        verify_bundle(bundle)
        print('DRY RUN ONLY: checksum verification passed; no hardware probes or processes started.')
        print('Plan: protected pictures (DMA-BUF when a render node is available) + current default ALSA hardware sink; short check, then 1800 valid presentation seconds, capped at 60 wall minutes.')
        print('Display: existing Wayland window and presentation feedback; suppressed/throttled callbacks produce INVALID intervals.')
        print('Normal, failed and interrupted runs verify owned RAM scratch cleanup and preserve failures.')
        return 0
    os.umask(0o077)
    state = state_directory(bundle)
    state.mkdir(parents=True, exist_ok=True)
    with (state / '.run.lock').open('a') as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as error:
            raise RunFailure('Another Alloy guest test is active. Wait for it to finish.') from error
        if args.cleanup:
            runtime = bundle / 'runtime'
            require(not runtime.is_symlink(), 'Refusing to remove a symlinked runtime directory.')
            if runtime.exists():
                shutil.rmtree(runtime)
            print('Runtime removed. Results, fixtures and support files are kept; no RAM entries were deleted.')
            return 0
        try:
            session = wayland_session()
        except RunFailure as error:
            print(str(error), flush=True)
            return 1
        results_root = results_directory(state)
        results_root.mkdir(exist_ok=True)
        stamp = datetime.datetime.now().astimezone().strftime('%Y-%m-%d_%H%M%S')
        label = 'interactive-' if args.interactive is not None else 'desktop-impact-' if impact else ''
        results = Path(tempfile.mkdtemp(prefix=stamp + '-' + label, dir=results_root))
        if args.interactive is not None:
            return interactive_session(bundle, results, args.interactive, args.native_frame_timing, session,
                                       render_node=args.render_node, media_diagnostics=args.media_diagnostics)
        sys.path.insert(0, str(bundle / 'support'))
        from guest_test_support.media import analyze
        stages = {}
        whole_scratch = ScratchTracker(os.getpid())
        control = hardware = None
        acceptance_provenance = {}
        wall_deadline = wall_time() + RUN_WALL_CAP
        try:
            # Unix-domain sockets need the short caller-supplied TMPDIR, not
            # the nested control or app scratch paths under results/.
            isolation_dir = None
            if args.desktop_isolation:
                require(os.environ.get('TMPDIR'), 'Set TMPDIR to a short disk-backed directory for the isolation proof.')
                isolation_dir = Path(os.environ['TMPDIR']).resolve(strict=True)
            metadata = verify_bundle(bundle)
            if metadata.get('acceptance_identity'):
                acceptance_provenance = dict(acceptance_identity=metadata['acceptance_identity'],
                                             bundle_sha256=sha256(bundle / 'SHA256SUMS'))
            if impact:
                require(metadata.get('desktop_impact'), 'This bundle does not include the desktop-impact probe.')
            # Keep even pactl's client cookie/config/temp writes private.
            # Capture the existing user-session socket before replacing XDG paths.
            server = os.environ.get('PULSE_SERVER') or 'unix:' + os.environ.get('XDG_RUNTIME_DIR', '') + '/pulse/native'
            control = Path(tempfile.mkdtemp(prefix='control-', dir=results))
            private = environment(control, bundle / 'runtime', dict(audio_server=server, sink=dict(name=''), **session))
            for key in ('HOME', 'TMPDIR', 'XDG_CONFIG_HOME', 'XDG_CACHE_HOME', 'XDG_DATA_HOME',
                         'XDG_STATE_HOME', 'PULSE_SERVER', 'DBUS_SESSION_BUS_ADDRESS',
                        'DBUS_SYSTEM_BUS_ADDRESS'):
                os.environ[key] = private[key]
            hardware = preflight(bundle, metadata, results, render_node=args.render_node,
                                 stages=requested_stages, desktop_impact_mode=impact)
            save(results / 'hardware.json', hardware)
            # Reap adopted descendants from our own children, not desktop processes.
            require(ctypes.CDLL(None, use_errno=True).prctl(36, 1, 0, 0, 0) == 0,
                    'Cannot establish owned-child cleanup.')
            if impact:
                run_desktop_impact(bundle, results, args.desktop_impact, hardware, analyze, stages)
            else:
                for name, seconds in requested_stages:
                    print(f'Running {name} check ({seconds} seconds), with sound on {hardware["sink"]["name"]}.', flush=True)
                    stage_deadline = min(wall_deadline, wall_time() + SHORT_STAGE_WALL_CAP) if name == 'short' else wall_deadline
                    stages[name] = run_stage(bundle, results, name, seconds, hardware, analyze, stage_deadline,
                                             input_probes=args.input_probes or 0, native_frame_timing=args.native_frame_timing,
                                             desktop_isolation_dir=isolation_dir)
                    if ('error' in stages[name] or 'receipt_error' in stages[name] or
                        stages[name].get('collection', {}).get('output_unavailable') or wall_time() >= wall_deadline):
                        break
        except KeyboardInterrupt:
            save(results / 'interrupted.json', dict(error='Stopped with Ctrl-C.', passed=False))
            print('\nStopped. Failure and scratch cleanup details are in ' + str(results))
            return 130
        except Exception as error:
            save(results / 'preflight-failure.json', dict(error=str(error), passed=False))
            print('FAIL - ' + str(error), flush=True)
            return 1
        finally:
            for stage in stages.values():
                whole_scratch.owned.update(stage['scratch_cleanup'].get('observed_owned', {}))
            try:
                scratch_check = whole_scratch.finish()
            except OSError as error:
                scratch_check = dict(passed=False, leftovers=[], error=str(error))
            save(results / 'scratch-cleanup.json', scratch_check)
            if 'error' in scratch_check:
                print('FAIL - could not verify RAM scratch cleanup: ' + scratch_check['error'])
            if scratch_check['leftovers']:
                print('FAIL - new RAM scratch entries remain; ownership details are recorded, and nothing was deleted:')
                for entry in scratch_check['leftovers']:
                    print('  ' + entry['path'])
            control_error = None
            if control:
                try:
                    shutil.rmtree(control)
                except OSError as error:
                    control_error = str(error)
                    print('FAIL - private control-directory cleanup: ' + control_error)
            passed = not control_error and scratch_check['passed'] and len(stages) == len(requested_stages) and all(v['passed'] for v in stages.values())
            status = 'PASS' if passed else 'FAIL'
            if (not control_error and scratch_check['passed'] and not passed and
                (len(stages) == len(requested_stages) or any('receipt_error' in s for s in stages.values())) and
                all(s.get('status') in ('PASS', 'INVALID') for s in stages.values())):
                status = 'INVALID'
            impact_receipt = {}
            if impact:
                issues = desktop_impact.comparison_issues(stages)
                impact_receipt = dict(comparable=bool(passed and not issues), comparison_issues=issues)
                if passed and issues:
                    status, passed = 'INVALID', False
            save(results / 'summary.json', dict(stages=stages, scratch_cleanup=scratch_check,
                  gpu=hardware.get('gpu') if hardware else None,
                 control_cleanup_error=control_error, passed=bool(passed), status=status,
                  mode=('desktop-impact' if impact else 'desktop-isolation' if args.desktop_isolation else 'input-diagnostic' if args.input_probes is not None
                        else 'short-only' if args.short_only else 'full'),
                  native_frame_timing=args.native_frame_timing,
                 full_acceptance=bool(passed and not diagnostic_short and not impact),
                 **impact_receipt, **acceptance_provenance))
            if impact:
                print_desktop_impact(stages, issues)
            else:
                if diagnostic_short:
                    print('SHORT CHECK ONLY - sustained acceptance was not run.', flush=True)
                print_table(stages, passed, status)
            print('Results: ' + str(results), flush=True)
        return 0 if passed else 1


if __name__ == '__main__':
    try:
        raise SystemExit(main())
    except (RunFailure, OSError, ValueError) as error:
        print('FAIL - ' + str(error), file=sys.stderr)
        raise SystemExit(1)
