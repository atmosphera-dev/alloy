# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Shared strace patterns for the regular and guest native-access checks."""
import re

DEVICE = re.compile(
    r'/dev/(snd(?:/|"|>)|video[0-9]*|v4l(?:/|"|>)|media[0-9]+|dsp(?:[0-9]+)?(?:"|>))', re.I)
AUDIO_SOCKET = re.compile(
    r'(?:sun_path=@?"?|<(?:UNIX|socket)[^>]*)[^"\n]{0,200}(?:pulse|pipewire|jackd)',
    re.I)
