#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""The provider receipts the v3 contract cases (capture_contract.mjs) must
print, shared by the guest and regular camera harnesses.

Rows are (stream id,) starts and (stream id, reason) ends in printed order,
from ALLOY_LIFETIME_<kind>_START/END, where the kind is CAMERA, or MIC for
the microphone cases ("mic-" modes).
"""
PAGE_ABORTED, TRACK_STOPPED, REVOKED, DEVICE_REMOVED, UNBOUND, START_FAILED = 1, 2, 4, 5, 6, 9
RECONFIGURE = 11
CAMERA_CONTRACT_MODES = ('unbind', 'app-end', 'revoke')
CONTRACT_MODES = CAMERA_CONTRACT_MODES + tuple('mic-' + m for m in CAMERA_CONTRACT_MODES)


def contract_kind(mode):
    """The receipt kind whose streams |mode| checks: CAMERA or MIC."""
    if mode in CAMERA_CONTRACT_MODES:
        return 'CAMERA'
    if mode in CONTRACT_MODES:
        return 'MIC'
    raise ValueError(mode)


def unbound_receipts(mode):
    """OnUnbound receipts per case: the unbind cases have two bindings."""
    return 2 if mode in ('unbind', 'mic-unbind') else 1


def contract_ends_ok(mode, starts, ends):
    """True when the streams of |mode| started and ended as v3 says."""
    contract_kind(mode)
    rule = mode.removeprefix('mic-')
    ids = [row[0] for row in starts]
    if rule == 'unbind':
        # Unbind mid-capture ends the first stream UNBOUND; the page stops
        # the stream of the new binding.
        return len(ids) == 2 and ends == [(ids[0], UNBOUND), (ids[1], TRACK_STOPPED)]
    if rule == 'app-end':
        # End() ends the stream REVOKED; the page asks again and stops it.
        return len(ids) == 2 and ends == [(ids[0], REVOKED), (ids[1], TRACK_STOPPED)]
    # revoke: RevokeGrants ends both streams of the grant REVOKED (either
    # order), then the page asks again and stops the third.
    return (len(ids) == 3 and len(ends) == 3 and
            sorted(ends[:2]) == sorted([(ids[0], REVOKED), (ids[1], REVOKED)]) and
            ends[2] == (ids[2], TRACK_STOPPED))


# The one-kind cases (start answers, v3 section 4, row 2, Clarifications 1
# and 4; write results, rows 3-5; device removal, section 2, row 4; the
# microphone's mute, Clarification 3; another camera picked, decision (f)) and the
# combined microphone and camera cases (Note (4), Clarifications 6-7).
START_MODES = tuple(f'{kind}start-{reason}' for kind in ('', 'mic-')
                    for reason in ('busy', 'not-found', 'not-allowed', 'error')) + \
    tuple(kind + case for kind in ('', 'mic-')
          for case in ('started-retry', 'writes', 'removal')) + ('mic-mute', 'pick-other')
COMBINED_MODES = ('combined', 'combined-reuse', 'combined-exact', 'combined-start-fail')
# applyConstraints to the camera's other format (v3 section 4, row 9;
# Clarification 2).
RECONFIGURE_MODES = ('reconfigure', 'reconfigure-abort')
CASE_MODES = START_MODES + COMBINED_MODES + RECONFIGURE_MODES


def expected_reasons(mode):
    """Per kind (MIC, CAMERA), the end reasons of |mode|'s streams in start
    order; the page stops whatever it got (TRACK_STOPPED)."""
    if mode in START_MODES:
        kind, other = ('MIC', 'CAMERA') if mode.startswith('mic-') else ('CAMERA', 'MIC')
        if mode.endswith('removal'):
            # Removed, then asked again once republished, and stopped.
            return {kind: [DEVICE_REMOVED, TRACK_STOPPED], other: []}
        failed = mode.removeprefix('mic-').startswith('start-')
        return {kind: [START_FAILED if failed else TRACK_STOPPED], other: []}
    if mode in RECONFIGURE_MODES:
        second = PAGE_ABORTED if mode == 'reconfigure-abort' else TRACK_STOPPED
        return {'CAMERA': [RECONFIGURE, second], 'MIC': []}
    if mode == 'combined':
        return {'MIC': [TRACK_STOPPED], 'CAMERA': [TRACK_STOPPED]}
    if mode == 'combined-reuse':
        # The camera-only stream, then the combined request's two.
        return {'MIC': [TRACK_STOPPED], 'CAMERA': [TRACK_STOPPED, TRACK_STOPPED]}
    if mode == 'combined-exact':
        return {'MIC': [REVOKED, TRACK_STOPPED], 'CAMERA': [REVOKED, TRACK_STOPPED]}
    if mode == 'combined-start-fail':
        return {'MIC': [START_FAILED], 'CAMERA': [START_FAILED]}
    raise ValueError(mode)


def case_ends_ok(reasons, starts, ends):
    """True when the streams started (|starts|) ended once each, in start
    order, with |reasons|."""
    ids = [row[0] for row in starts]
    return len(ids) == len(reasons) and ends == list(zip(ids, reasons))
