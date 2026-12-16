#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Check strace -ff outputs under <evidence>/cases/*/syscalls.* for native capture access.

Zero native capture devices, zero capture portals (ScreenCast, Camera,
RemoteDesktop) and zero Pulse/PipeWire/JACK access in every case, except that
cases named in --enumeration may run output discovery (2A (b2)): failed Pulse
connects and failed /dev/snd/controlC* opens by the retained ALSA output fallback.
Other portal traffic (Secret, Settings) is counted and reported, not capture.
Note (8): a case counts only when its
harness recorded a whole trace (<case>/trace-complete.json ok; for a
'+tracer-killed' negative control, ok means its trace check failed as
required). Prints a short summary; exit 1 on violation.
"""
import argparse, json, re, sys
from collections import Counter
from pathlib import Path
from native_trace_rules import AUDIO_SOCKET, DEVICE

sound_library = re.compile(r'libpulse|pipewire', re.I)
capture_portal = re.compile(r'org\.freedesktop\.(?:impl\.)?portal\.(?:ScreenCast|Camera|RemoteDesktop)')
any_portal = re.compile(r'org\.freedesktop\.(?:impl\.)?portal[A-Za-z.]*')
alsa_output_probe = re.compile(r'\b(?:open|openat2?)\([^"]*"/dev/snd/controlC[0-9]+",')
unix_connect = re.compile(r'\bconnect\([^,]+,\s*\{sa_family=AF_UNIX,\s*sun_path=@?"([^"]+)"')
syscall_failure = re.compile(r'\)\s+= -1 ([A-Z][A-Z0-9]*)\b')
unconfirmed_connect = {'EINPROGRESS', 'EALREADY', 'EISCONN', 'EINTR'}


def is_failed_output_discovery(row):
    failure = syscall_failure.search(row)
    if not failure:
        return False
    if alsa_output_probe.search(row):
        return True
    address = unix_connect.search(row)
    if not address or failure[1] in unconfirmed_connect:
        return False
    path = address[1].lower()
    return 'pulse' in path and 'pipewire' not in path and 'jackd' not in path


parser = argparse.ArgumentParser(); parser.add_argument('evidence', type=Path)
parser.add_argument('--enumeration', nargs='*', default=[]); args = parser.parse_args()
summary, ok = {}, True
for case in sorted(args.evidence.glob('cases/*')):
    traces = sorted(case.glob('syscalls.*'))
    enum = case.name in args.enumeration
    native, sound_rows, portals, types = [], [], Counter(), set()
    for path in traces:
        for row in path.read_text(errors='replace').splitlines():
            alsa_control = enum and alsa_output_probe.search(row)
            if capture_portal.search(row) or (DEVICE.search(row) and not alsa_control):
                native.append(f'{path.name}: {row[:160]}')
            if alsa_control or AUDIO_SOCKET.search(row) or sound_library.search(row):
                sound_rows.append(row)
            portals.update(any_portal.findall(row))
            m = re.search(r'execve\(.*--(?:utility-sub-)?type=([\w.-]+)', row)
            if m: types.add(m.group(1))
    bad_sound = [r for r in sound_rows if not enum or not is_failed_output_discovery(r)]
    record = case / 'trace-complete.json'
    complete = json.loads(record.read_text()) if record.is_file() else {'ok': False}
    case_ok = bool(traces) and 'zygote' in types and not native and not bad_sound \
        and complete['ok']
    ok &= case_ok
    summary[case.name] = dict(ok=case_ok, trace_complete=complete, threads=len(traces),
                              types=sorted(types),
                              native=native[:3], sound_rows=len(sound_rows),
                              sound_violations=[r[:160] for r in bad_sound[:3]],
                              other_portals=dict(portals))
json.dump(summary, open(args.evidence / 'no-native.json', 'w'), indent=1)
for name, s in summary.items():
    print(name, 'ok' if s['ok'] else 'FAIL', 'trace', s['trace_complete'].get(
        'negative_control', 'complete' if s['trace_complete']['ok'] else 'INCOMPLETE'), s['threads'], 'sound', s['sound_rows'], s['native'][:1], s['sound_violations'][:1])
sys.exit(0 if summary and ok else 1)
