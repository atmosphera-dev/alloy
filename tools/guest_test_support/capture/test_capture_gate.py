#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Negative controls for the capture harness's trace and fixture verdicts."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

import run_guest_peer
import run_regular_display

SCANNER = Path(__file__).with_name('check_no_native.py')


class CaptureGateTest(unittest.TestCase):
    def test_quoted_native_socket_rows_are_rejected_by_both_scanners(self):
        coverage = ('execve("alloy_guest_host", ["--type=zygote"], 0) = 0\n'
                    'execve("alloy_guest_engine", ["engine"], 0) = 0\n')
        for protocol, path in (('Pulse', '/run/user/1000/pulse/native'),
                               ('PipeWire', '/run/user/1000/pipewire-0'),
                               ('JACK', '/dev/shm/jackd/default')):
            with self.subTest(protocol=protocol), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                case = root / 'cases' / 'capture'
                case.mkdir(parents=True)
                (case / 'trace-complete.json').write_text('{"ok": true}')
                row = f'connect(7, {{sa_family=AF_UNIX, sun_path="{path}"}}, 32) = -1 ENOENT\n'
                for filename in ('syscalls.1', 'trace.1'):
                    (case / filename).write_text(coverage)
                run_guest_peer.check_no_native(case)
                positive = subprocess.run([sys.executable, SCANNER, root], capture_output=True,
                                          text=True, timeout=30)
                self.assertEqual(positive.returncode, 0, positive.stderr)
                for filename in ('syscalls.1', 'trace.1'):
                    (case / filename).write_text(coverage + row)
                failures = []
                try:
                    run_guest_peer.check_no_native(case)
                except AssertionError as error:
                    self.assertIn(path, str(error))
                else:
                    failures.append('peer')
                result = subprocess.run([sys.executable, SCANNER, root], capture_output=True,
                                        text=True, timeout=30)
                if result.returncode != 1:
                    failures.append('regular')
                else:
                    violation = json.loads((root / 'no-native.json').read_text())['capture']
                    if not violation['sound_violations']:
                        failures.append('regular (no sound violation)')
                self.assertEqual(failures, [])

    def test_enumeration_allows_only_failed_pulse_and_alsa_control_probes(self):
        pulse = 'connect(7, {sa_family=AF_UNIX, sun_path="/run/user/1000/pulse/native"}, 32)'
        pulse_alt = 'connect(7, {sa_family=AF_UNIX, sun_path="/run/custom/pulse"}, 32)'
        pipewire = 'connect(7, {sa_family=AF_UNIX, sun_path="/run/user/1000/pipewire-0"}, 32)'
        jack = 'connect(7, {sa_family=AF_UNIX, sun_path="/dev/shm/jackd/default"}, 32)'
        alsa = 'openat(AT_FDCWD, "/dev/snd/controlC15", O_RDWR|O_CLOEXEC)'
        pcm = 'openat(AT_FDCWD, "/dev/snd/pcmC0D0c", O_RDWR|O_CLOEXEC)'
        cases = (
            ('failed Pulse', f'{pulse} = -1 ENOENT (No such file or directory)', True),
            ('refused Pulse', f'{pulse_alt} = -1 ECONNREFUSED (Connection refused)', True),
            ('pending Pulse', f'{pulse} = -1 EINPROGRESS (Operation now in progress)', False),
            ('successful Pulse', f'{pulse} = 0', False),
            ('successful alternate Pulse', f'{pulse_alt} = 0', False),
            ('successful PipeWire', f'{pipewire} = 0', False),
            ('failed PipeWire', f'{pipewire} = -1 ENOENT (No such file or directory)', False),
            ('successful JACK', f'{jack} = 0', False),
            ('failed JACK', f'{jack} = -1 ENOENT (No such file or directory)', False),
            ('failed ALSA control', f'{alsa} = -1 ENOENT (No such file or directory)', True),
            ('successful ALSA control', f'{alsa} = 8</dev/snd/controlC15>', False),
            ('failed ALSA capture PCM', f'{pcm} = -1 ENOENT (No such file or directory)', False),
            ('writable Pulse library',
             'openat(AT_FDCWD, "/lib/libpulse.so.0", O_RDWR|O_CLOEXEC) = 8', False),
            ('writable ALSA Pulse plugin',
             'open("/lib/libasound_module_conf_pulse.so", O_WRONLY) = -1 EACCES', False),
            ('create Pulse config',
             'openat2(AT_FDCWD, "/etc/pulse/client.conf", '
             '{flags=O_RDONLY|O_CREAT, mode=0644, resolve=0}, 24) = 8', False),
            ('truncate ALSA Pulse config',
             'open("/etc/alsa/conf.d/99-pulse.conf", O_RDONLY|O_TRUNC) = 8', False),
            ('read-only PipeWire library',
             'openat(AT_FDCWD, "/lib/libpipewire-0.3.so.0", O_RDONLY) = 8', False),
            ('read-only JACK library',
             'openat(AT_FDCWD, "/lib/libjack.so.0", O_RDONLY) = 8', False),
            ('Pulse library under a JACK path',
             'openat(AT_FDCWD, "/lib/jack/libpulse.so.0", O_RDONLY) = 8', False),
            ('successful JACK control socket',
             'connect(7, {sa_family=AF_UNIX, sun_path="/dev/shm/jack_1000/default/jack_0"}, 32) = 0',
             False),
        )
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            case = root / 'cases' / 'granted'
            case.mkdir(parents=True)
            (case / 'trace-complete.json').write_text('{"ok": true}')
            for label, row, allowed in cases:
                with self.subTest(label=label):
                    (case / 'syscalls.1').write_text(
                        'execve("cefclient", ["--type=zygote"], 0) = 0\n' + row + '\n')
                    result = subprocess.run(
                        [sys.executable, SCANNER, root, '--enumeration', 'granted'],
                        capture_output=True, text=True, timeout=30)
                    self.assertEqual(result.returncode, 0 if allowed else 1, result.stdout)
                    summary = json.loads((root / 'no-native.json').read_text())['granted']
                    self.assertIs(summary['ok'], allowed)
                    if not allowed:
                        self.assertTrue(summary['native'] or summary['sound_violations'])

    def test_read_only_pulse_discovery_requires_enumeration(self):
        pulse_connect = ('connect(7, {sa_family=AF_UNIX, sun_path="/run/user/1000/pulse/native"},'
                         ' 32) = -1 ENOENT (No such file or directory)')
        opens = (
            'openat(AT_FDCWD</work>, "/lib/libpulse.so.0", O_RDONLY|O_CLOEXEC) = '
            '8</lib/libpulse.so.0.24.2>',
            'openat(AT_FDCWD, "/lib/alsa-lib/libasound_module_conf_pulse.so", O_RDONLY) = 8',
            'open("/lib/pulseaudio/libpulsecommon-16.1.so", O_RDONLY|O_CLOEXEC) = 8',
            'openat(AT_FDCWD, "/etc/alsa/conf.d/99-pulse.conf", O_RDONLY) = '
            '8</usr/share/alsa/alsa.conf.d/pulse.conf>',
            'openat2(AT_FDCWD, "/etc/pulse/client.conf", '
            '{flags=O_RDONLY|O_CLOEXEC, resolve=0}, 24) = 8',
        )
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            case = root / 'cases' / 'av'
            case.mkdir(parents=True)
            (case / 'trace-complete.json').write_text('{"ok": true}')
            groups = [(row,) for row in opens] + [(*opens, pulse_connect)]
            for rows in groups:
                for enumeration in (True, False):
                    with self.subTest(rows=rows, enumeration=enumeration):
                        (case / 'syscalls.1').write_text(
                            'execve("cefclient", ["--type=zygote"], 0) = 0\n'
                            + '\n'.join(rows) + '\n')
                        options = ['--enumeration', 'av'] if enumeration else []
                        result = subprocess.run([sys.executable, SCANNER, root, *options],
                                                capture_output=True, text=True, timeout=30)
                        self.assertEqual(result.returncode, 0 if enumeration else 1, result.stdout)
                        summary = json.loads((root / 'no-native.json').read_text())['av']
                        self.assertEqual(summary['sound_rows'], len(rows))
                        self.assertIs(summary['ok'], enumeration)

    def test_display_fault_fails_even_with_passing_receipts(self):
        for mode, end in (('close', run_regular_display.VIEW_CLOSED),
                          ('navigate', run_regular_display.DOCUMENT_ENDED)):
            with self.subTest(mode=mode):
                rows = ['ALLOY_DISPLAY_REQUEST 4', 'ALLOY_DISPLAY_START 4 1',
                        f'ALLOY_DISPLAY_END 4 {end}', 'ALLOY_DISPLAY_UNBOUND']
                self.assertTrue(run_regular_display.verify(mode, rows))
                self.assertFalse(run_regular_display.verify(
                    mode, [*rows, 'ALLOY_CAPTURE_FIXTURE_FAULT display start']))
