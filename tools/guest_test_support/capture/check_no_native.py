#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Check strace -ff outputs under <evidence>/cases/*/syscalls.* for native capture access.

Zero native capture devices, zero capture portals (ScreenCast, Camera,
RemoteDesktop) and zero Pulse/PipeWire/JACK access in every case, except that
cases named in --enumeration may run output discovery (2A (b2)): failed Pulse
connects and the retained ALSA output fallback's /dev/snd/controlC* opens, but no
successful Pulse connection and no capture PCM (/dev/snd/pcmC*c) or video device. Other portal traffic (Secret, Settings) is
counted and reported, not capture. Note (8): a case counts only when its
harness recorded a whole trace (<case>/trace-complete.json ok; for a
'+tracer-killed' negative control, ok means its trace check failed as
required). Prints a short summary; exit 1 on violation.
"""
import argparse, json, re, sys
from collections import Counter
from pathlib import Path
device = re.compile(r'/dev/(snd(?:/|"|>)|video[0-9]*|v4l(?:/|"|>)|media[0-9]+|dsp(?:[0-9]+)?(?:"|>))', re.I)
sound = re.compile(r'(sun_path=|<(?:UNIX|socket)[^>]*)(?:[^"\n]{0,200})(?:pulse|pipewire|jackd)|libpulse|pipewire', re.I)
capture_portal = re.compile(r'org\.freedesktop\.(?:impl\.)?portal\.(?:ScreenCast|Camera|RemoteDesktop)')
any_portal = re.compile(r'org\.freedesktop\.(?:impl\.)?portal[A-Za-z.]*')
pulse_connect_ok = re.compile(r'connect\(.*pulse/native.*\) = 0')
alsa_output_probe = re.compile(r'"/dev/snd/controlC[0-9]+"')
def alloy_ok(row):
    return bool(alsa_output_probe.search(row)) and not capture_portal.search(row)
parser = argparse.ArgumentParser(); parser.add_argument('evidence', type=Path)
parser.add_argument('--enumeration', nargs='*', default=[]); args = parser.parse_args()
summary, ok = {}, True
for case in sorted(args.evidence.glob('cases/*')):
    traces = sorted(case.glob('syscalls.*'))
    native, sound_rows, portals, types = [], [], Counter(), set()
    for path in traces:
        for row in path.read_text(errors='replace').splitlines():
            if device.search(row) or capture_portal.search(row):
                if case.name in args.enumeration and alloy_ok(row):
                    sound_rows.append(row)
                else:
                    native.append(f'{path.name}: {row[:160]}')
            if sound.search(row):
                sound_rows.append(row)
            portals.update(any_portal.findall(row))
            m = re.search(r'execve\(.*--(?:utility-sub-)?type=([\w.-]+)', row)
            if m: types.add(m.group(1))
    enum = case.name in args.enumeration
    bad_sound = [r for r in sound_rows if not enum or pulse_connect_ok.search(r)]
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
