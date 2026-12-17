# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Phase 2C echo proof: the plan's pass rules over the echo page's levels
(echo_probe.html) and the echo fixture's receipts (echo_fixture.h).

Levels are dB of mean power. ERLE is the far-end component with
echoCancellation false minus with it true, in the same run setup.
"""

ERLE_MIN_DB = 15.0      # plan 3.3: echo removed
NEAR_MAX_DB = 3.0       # plan 3.3: near end kept
# A control must not show the reduction: its far-end drop against
# echoCancellation false stays under ERLE_MIN_DB. (The processing path alone,
# with echo cancellation on but nothing to cancel against, measures about
# 5.5 dB lower: the drop is reported.)
CONTROL_MAX_DB = ERLE_MIN_DB
MEASURE_MAX_DB = 3.0    # with echoCancellation false the far end measures as injected

# alloy_capture_end_reason_t
UNBOUND, VIEW_CLOSED = 6, 7
# alloy_capture_write_result_t order in ALLOY_ECHO_WRITES
WRITE_RESULTS = ('accepted', 'full', 'invalid', 'ended')


def reduction(off, on, key):
    """The far end's drop in dB from |off| to |on| at |key|, or None."""
    if off.get(key) is None or on.get(key) is None:
        return None
    return round(off[key] - on[key], 2)


def page_ok(result, ec):
    """A page result recorded at 48 kHz with the requested processing."""
    return ('error' not in result and result.get('rate') == 48000 and
            result.get('ec') == ec and result.get('echoCancellation') == ec)


def judge_delay(off, on, control, control_name):
    """One view and delay: ERLE in segment 1, the near end in segment 2, the
    double-talk values, the echoCancellation-false measurement and one
    control (no reference, or the reference fed silence)."""
    erle = reduction(off, on, 'seg1_far')
    near = reduction(off, on, 'seg2_near')
    control_drop = reduction(off, control, 'seg1_far')
    measured = None if off.get('seg1_far') is None else round(
        off['seg1_far'] - off['injected_far'], 2)
    rules = {
        'pages': page_ok(off, False) and page_ok(on, True) and page_ok(control, True),
        'erle': erle is not None and erle >= ERLE_MIN_DB,
        'near': near is not None and abs(near) <= NEAR_MAX_DB,
        'control_' + control_name: control_drop is not None and control_drop < CONTROL_MAX_DB,
        'control_ec_false': measured is not None and abs(measured) <= MEASURE_MAX_DB,
    }
    values = {
        'erle_db': erle, 'near_diff_db': near,
        'double_talk': {'far_off': off.get('seg3_far'), 'far_on': on.get('seg3_far'),
                        'near_off': off.get('seg3_near'), 'near_on': on.get('seg3_near'),
                        'erle_db': reduction(off, on, 'seg3_far')},
        control_name + '_drop_db': control_drop,
        'ec_false_vs_injected_db': measured,
    }
    return all(rules.values()), {'rules': rules, 'values': values}


def judge_reset(off, on):
    """Reset(): ERLE holds again in the second half after the reset."""
    after = reduction(off, on, 'after_far')
    rules = {'pages': page_ok(off, False) and page_ok(on, True),
             'erle_after_reset': after is not None and after >= ERLE_MIN_DB}
    return all(rules.values()), {'rules': rules, 'values': {
        'erle_before_db': reduction(off, on, 'seg1_far'), 'erle_after_db': after}}


def judge_null(off, on, guest):
    """SetPlayoutReference(null) mid-capture: removed before; in a guest view
    (no reference without the app's) the echo returns after."""
    before = reduction(off, on, 'seg1_far')
    after = reduction(off, on, 'after_far')
    rules = {'pages': page_ok(off, False) and page_ok(on, True),
             'erle_before': before is not None and before >= ERLE_MIN_DB}
    if guest:
        rules['echo_returns'] = after is not None and after < CONTROL_MAX_DB
    return all(rules.values()), {'rules': rules, 'values': {
        'erle_before_db': before, 'drop_after_db': after}}


def judge_reference_lifetime(event, rings, unmaps, detaches, unbinds, close_views, packets):
    """The guest lifetime rules for |event| ('null', 'unbind' or 'close') on
    the app's own trace: |rings| the sizes of the rings it created, |unmaps|
    the times it unmapped the reference ring, and the times of its detach,
    unbind, close-view and reference packet sends. The binding's reference
    ends on the wire at its detach, its unbind or the view's close-view
    message; no reference packet is sent after that end."""
    end = {'null': detaches, 'unbind': unbinds, 'close': close_views}[event]
    end = min(end) if end else None
    late = [t for t in packets if end is not None and t > end]
    rules = {
        'two_rings': len(rings) == 2,
        'ring_unmapped_once': len(unmaps) == 1,
        'detach_sent': len(detaches) == (1 if event == 'null' else 0),
        'packets_before_end': bool(packets) and end is not None and not late,
    }
    return all(rules.values()), {'rules': rules, 'end': end, 'unmaps': unmaps,
                                 'detaches': detaches, 'packets': len(packets),
                                 'late_packets': late}


def receipts(log, prefix):
    """The fields of each |prefix| line in |log| (a list of lines)."""
    return [line[len(prefix):].split() for line in log if line.startswith(prefix)]


def writes(log):
    """ALLOY_ECHO_WRITES: microphone writes missed and the reference write
    results before and after the event, or None."""
    rows = receipts(log, 'ALLOY_ECHO_WRITES ')
    if len(rows) != 1:
        return None
    f = rows[0]
    if len(f) != 12 or f[0] != 'mic_missed' or f[2] != 'ref_before' or f[7] != 'ref_after':
        return None
    numbers = [int(x) for x in f[3:7] + f[8:12]]
    return {'mic_missed': int(f[1]),
            'ref_before': dict(zip(WRITE_RESULTS, numbers[:4])),
            'ref_after': dict(zip(WRITE_RESULTS, numbers[4:]))}


def judge_ending(log, reason):
    """The stream ends once with |reason| and the binding unbinds once,
    after it; no fixture fault."""
    ends = receipts(log, 'ALLOY_ECHO_END ')
    unbound = receipts(log, 'ALLOY_ECHO_UNBOUND ')
    order = [line.split()[0] for line in log
             if line.startswith(('ALLOY_ECHO_END ', 'ALLOY_ECHO_UNBOUND '))]
    rules = {
        'one_ending': [e[1] for e in ends] == [str(reason)],
        'one_unbound': len(unbound) == 1,
        'order': order == ['ALLOY_ECHO_END', 'ALLOY_ECHO_UNBOUND'],
        'no_fault': not any('ALLOY_CAPTURE_FIXTURE_FAULT' in line for line in log),
    }
    return all(rules.values()), {'rules': rules, 'ends': ends, 'unbound': unbound}
