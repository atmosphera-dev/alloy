# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Outcome assertions shared by the regular and guest interactive input lanes."""


def repeat_stops_on_blur(trusted, blur_sequence):
    """Require repeat on the X press still held at blur, not an earlier press."""
    held = repeated = False
    for row in trusted:
        kind = row['type']
        if row['seq'] > blur_sequence:
            if kind == 'keydown' and row['repeat']:
                return False
        elif kind in ('keydown', 'keyup') and row['code'] == 'KeyX':
            if kind == 'keyup' or not row['repeat']:
                held, repeated = kind == 'keydown', False
            elif held:
                repeated = True
    return held and repeated


def check_input(rows, layout):
    """Return named failures without short-circuiting the red run."""
    rows = sorted(rows, key=lambda row: row['seq'])
    trusted = [r for r in rows if r.get('trusted')]

    def of(kind, target=None):
        return [r for r in trusted if r['type'] == kind and
                (target is None or r['target'] == target)]

    # The list's li children win the hit test; the captured wheel event still
    # scrolls the list. Selector containment is recorded by the page observer.
    wheel = [r for r in of('wheel') if r.get('onList')]
    moves = of('pointermove', 'draw')
    key_down = of('keydown')
    key_up = of('keyup')
    edit = of('input', 'letters')
    blurs = of('window-blur')
    refocus = of('window-focus')
    # German swaps the physical Z and Y positions; do not use a synthetic map
    # which changes both the native keycode and the logical key identity.
    undo_code = {'us': 'KeyZ', 'de': 'KeyY'}[layout]
    checks = {
        'stroke-delivery': sum(r['buttons'] == 1 for r in moves) >= 2,
        'stroke-ink': any(r.get('ink') == [255, 255] for r in of('pointerup', 'draw')),
        'wheel-directions': [r['dy'] for r in wheel[:2]] == [40, -40],
        'wheel-detent': len(wheel) >= 2 and all(r['mode'] == 0 for r in wheel[:2]),
        'smooth-distance': [r['dy'] for r in wheel[2:]] == [3, 4, 1],
        'select-all': any(r['inputType'] == 'insertText' and r['value'] == 'x' for r in edit),
        'undo': any(r['inputType'] == 'historyUndo' and r['value'] == 'Alloy sample' for r in edit),
        'layout': any(r['key'] == 'z' and r['code'] == undo_code and r['ctrl'] for r in key_down),
        'modifier-down': any(r['code'] == 'ControlLeft' and r['ctrl'] for r in key_down),
        'modifier-up': any(r['code'] == 'ControlLeft' and not r['ctrl'] for r in key_up),
        'repeat': any(r['key'] == 'x' and r['repeat'] for r in key_down),
        'blur': bool(blurs) and any(r['seq'] > blurs[-1]['seq'] for r in refocus),
    }
    if blurs:
        checks['repeat-stops-on-blur'] = repeat_stops_on_blur(trusted, blurs[-1]['seq'])
    return [name for name, passed in checks.items() if not passed]
