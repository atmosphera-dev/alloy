#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Pure verification rules for M8 Gap 2 (Clarification 9) enumerateDevices()
and devicechange runtime proofs, shared by regular and guest runners."""

RAW_IDS = {
    'enum-mic-1', 'enum-mic-2', 'enum-mic-3', 'enum-mic-4',
    'enum-cam-1', 'enum-cam-2', 'enum-cam-3', 'enum-cam-4',
    'enum-grp-1', 'enum-grp-2', 'enum-grp-3', 'enum-grp-4',
}


def is_single_blank(entries, *, kind=None):
    return (
        isinstance(entries, list)
        and len(entries) == 1
        and (kind is None or entries[0].get('kind') == kind)
        and entries[0].get('deviceId') == ''
        and entries[0].get('label') == ''
        and entries[0].get('groupId') == ''
    )


def has_salted_ids_and_labels(entries, expected_labels, *, min_id_len=16):
    # Note: Brave's FarbleMediaDevices shuffles indices [1..end) of the combined
    # MediaDeviceInfoVector when >2 devices exist (standard Shields protection),
    # while keeping device[0] in place; default selection is verified directly
    # via unconstrained getUserMedia (defaultLabels) and audio[0].
    if not isinstance(entries, list) or len(entries) != len(expected_labels):
        return False, f'count {len(entries) if isinstance(entries, list) else None} != {len(expected_labels)}'
    labels = [e.get('label') for e in entries]
    if sorted(labels) != sorted(expected_labels):
        return False, f'labels {labels} != {list(expected_labels)}'
    device_ids = set()
    for e in entries:
        did = e.get('deviceId', '')
        gid = e.get('groupId', '')
        if len(did) < min_id_len or did in RAW_IDS or did in device_ids:
            return False, f'bad deviceId {did!r}'
        if len(gid) < min_id_len or gid in RAW_IDS:
            return False, f'bad groupId {gid!r}'
        device_ids.add(did)
    return True, 'ok'


def find_by_label(entries, label):
    for e in entries:
        if e.get('label') == label:
            return e
    return None


def device_ids(entries):
    return {entry['deviceId'] for entry in entries}


def judge_unbound(result):
    if not result or not result.get('ok'):
        return False, {'reason': 'missing or failed result', 'result': result}
    snap = result.get('snap', {})
    checks = {
        'audio_empty': snap.get('audio') == [],
        'video_empty': snap.get('video') == [],
        'no_events': result.get('eventCount') == 0,
    }
    return all(checks.values()), {'checks': checks, 'snap': snap}


def judge_ungranted(result):
    if not result or not result.get('ok'):
        return False, {'reason': 'missing or failed result', 'result': result}
    before = result.get('before', {})
    cleared = result.get('cleared', {})
    restored = result.get('restored', {})
    checks = {
        'before_audio_blank': is_single_blank(before.get('audio')),
        'before_video_blank': is_single_blank(before.get('video')),
        'cleared_audio_empty': cleared.get('audio') == [],
        'cleared_video_blank': is_single_blank(cleared.get('video')),
        'zero_events_after_clear': result.get('eventsAfterClear') == 0,
        'restored_audio_blank': is_single_blank(restored.get('audio')),
        'restored_video_blank': is_single_blank(restored.get('video')),
        'zero_events_total': result.get('eventCount') == 0,
    }
    return all(checks.values()), {'checks': checks}


def judge_granted(result):
    if not result or not result.get('ok'):
        return False, {'reason': 'missing or failed result', 'result': result}
    before = result.get('beforeGrant', {})
    after_grant = result.get('afterGrant', {})
    add_mic = result.get('afterAddMic', {})
    ren_mic = result.get('afterRenameMic', {})
    rem_mic = result.get('afterRemoveMic', {})
    add_cam = result.get('afterAddCam', {})
    ren_cam = result.get('afterRenameCam', {})
    rem_cam = result.get('afterRemoveCam', {})
    after_noop = result.get('afterNoop', {})

    checks = {}
    checks['before_audio_blank'] = is_single_blank(before.get('audio'))
    checks['before_video_blank'] = is_single_blank(before.get('video'))

    defaults = result.get('defaultLabels', {})
    checks['first_entry_default'] = (
        defaults.get('audio') == 'Alloy Mic One'
        and defaults.get('video') == 'Alloy Cam One'
    )

    ok, _ = has_salted_ids_and_labels(
        after_grant.get('audio'), ['Alloy Mic One', 'Alloy Mic Two'], min_id_len=32)
    checks['granted_audio'] = ok
    checks['audio_first_preserved'] = (
        bool(after_grant.get('audio'))
        and after_grant['audio'][0].get('label') == 'Alloy Mic One'
    )
    ok, _ = has_salted_ids_and_labels(
        after_grant.get('video'), ['Alloy Cam One', 'Alloy Cam Two'], min_id_len=32)
    checks['granted_video'] = ok
    checks['distinct_cam_groups'] = (
        len(after_grant.get('video', [])) == 2
        and after_grant['video'][0]['groupId'] != after_grant['video'][1]['groupId']
    )

    exact = result.get('exactLabels', {})
    checks['exact_gum_roundtrip'] = (
        exact.get('audio') == 'Alloy Mic One'
        and exact.get('video') == 'Alloy Cam One'
    )

    # Identical mic + format-only cam + add mic-3 => exactly 1 event.
    ok, _ = has_salted_ids_and_labels(
        add_mic.get('audio'),
        ['Alloy Mic One', 'Alloy Mic Two', 'Alloy Mic Three'])
    checks['add_mic_list'] = ok
    checks['add_mic_event_count_1'] = result.get('eventsAfterAddMic') == 1

    ok, _ = has_salted_ids_and_labels(
        ren_mic.get('audio'),
        ['Alloy Mic One', 'Alloy Mic Two Renamed', 'Alloy Mic Three'])
    checks['rename_mic_list'] = ok
    checks['rename_mic_event_count_2'] = result.get('eventsAfterRenameMic') == 2
    old_m2 = find_by_label(add_mic.get('audio', []), 'Alloy Mic Two')
    new_m2 = find_by_label(ren_mic.get('audio', []), 'Alloy Mic Two Renamed')
    checks['rename_mic_stable_id'] = bool(
        result.get('mic2FullIdStable')
        and old_m2 and new_m2 and old_m2['deviceId'] == new_m2['deviceId'])

    ok, _ = has_salted_ids_and_labels(
        rem_mic.get('audio'), ['Alloy Mic One', 'Alloy Mic Two Renamed'])
    checks['remove_mic_list'] = ok
    checks['remove_mic_event_count_3'] = result.get('eventsAfterRemoveMic') == 3

    ok, _ = has_salted_ids_and_labels(
        add_cam.get('video'),
        ['Alloy Cam One', 'Alloy Cam Two', 'Alloy Cam Three'])
    checks['add_cam_list'] = ok
    checks['add_cam_event_count_4'] = result.get('eventsAfterAddCam') == 4

    ok, _ = has_salted_ids_and_labels(
        ren_cam.get('video'),
        ['Alloy Cam One', 'Alloy Cam Two Renamed', 'Alloy Cam Three'])
    checks['rename_cam_list'] = ok
    checks['rename_cam_event_count_5'] = result.get('eventsAfterRenameCam') == 5
    old_c2 = find_by_label(add_cam.get('video', []), 'Alloy Cam Two')
    new_c2 = find_by_label(ren_cam.get('video', []), 'Alloy Cam Two Renamed')
    checks['rename_cam_stable_id'] = bool(
        result.get('cam2FullIdStable')
        and old_c2 and new_c2 and old_c2['deviceId'] == new_c2['deviceId'])

    ok, _ = has_salted_ids_and_labels(
        rem_cam.get('video'), ['Alloy Cam One', 'Alloy Cam Two Renamed'])
    checks['remove_cam_list'] = ok
    checks['remove_cam_event_count_6'] = result.get('eventsAfterRemoveCam') == 6

    before_audio_ok, _ = has_salted_ids_and_labels(
        rem_cam.get('audio'), ['Alloy Mic One', 'Alloy Mic Two Renamed'])
    ok_a, _ = has_salted_ids_and_labels(
        after_noop.get('audio'), ['Alloy Mic One', 'Alloy Mic Two Renamed'])
    ok_v, _ = has_salted_ids_and_labels(
        after_noop.get('video'), ['Alloy Cam One', 'Alloy Cam Two Renamed'])
    checks['noop_list_unchanged'] = (
        ok_a and ok_v and before_audio_ok and checks['remove_cam_list']
        and device_ids(after_noop['audio']) == device_ids(rem_cam['audio'])
        and device_ids(after_noop['video']) == device_ids(rem_cam['video'])
    )
    checks['noop_no_spurious_events'] = (
        result.get('eventsAfterNoop') == 6 and result.get('eventCount') == 6
    )

    return all(checks.values()), {'checks': checks, 'result_events': result.get('eventCount')}


def judge_revoke(result):
    if not result or not result.get('ok'):
        return False, {'reason': 'missing or failed result', 'result': result}
    pre = result.get('pre') or {}
    before = pre.get('beforeGrant', {})
    while_granted = pre.get('whileGranted', {})
    after_revoke = pre.get('afterRevoke', {})
    cleared_revoke = pre.get('clearedAfterRevoke', {})
    after_nav = result.get('afterNav', {})
    cleared_nav = result.get('clearedAfterNav', {})

    ok_a, _ = has_salted_ids_and_labels(
        while_granted.get('audio'), ['Alloy Mic One', 'Alloy Mic Two'])
    ok_v, _ = has_salted_ids_and_labels(
        while_granted.get('video'), ['Alloy Cam One', 'Alloy Cam Two'])

    checks = {
        'before_audio_blank': is_single_blank(before.get('audio')),
        'before_video_blank': is_single_blank(before.get('video')),
        'while_granted_exposed': ok_a and ok_v,
        'after_revoke_audio_blank': is_single_blank(after_revoke.get('audio')),
        'after_revoke_video_blank': is_single_blank(after_revoke.get('video')),
        'zero_events_before_post_revoke': pre.get('eventsBeforePostRevokeMutate') == 0,
        'cleared_after_revoke': cleared_revoke.get('audio') == [],
        'cleared_after_revoke_video_blank': is_single_blank(cleared_revoke.get('video'), kind='videoinput'),
        'zero_events_after_revoke': pre.get('eventsAfterRevokeMutate') == 0,
        'after_nav_audio_blank': is_single_blank(after_nav.get('audio')),
        'after_nav_video_blank': is_single_blank(after_nav.get('video')),
        'cleared_after_nav': cleared_nav.get('audio') == [],
        'cleared_after_nav_video_blank': is_single_blank(cleared_nav.get('video'), kind='videoinput'),
        'zero_events_after_nav': result.get('eventsAfterNav') == 0,
    }
    return all(checks.values()), {'checks': checks}
