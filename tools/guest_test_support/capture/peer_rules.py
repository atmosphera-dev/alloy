# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Phase 2C WebRTC loopback peer proof: the plan's pass rules (plan 3.4, 6).

Checks at the far side of a local RTCPeerConnection loopback:
- numbered camera frames arrive in order (encoder drops allowed, no reordering);
- numbered audio tones arrive in order (no reordering);
- A/V sync stays within the existing M4 limits:
    max_abs_offset_us <= 40000
    abs(drift_change_us) <= 20000
- display video numbered frames arrive in order (drops allowed, no reordering).
"""
import statistics

FRAME_PERIOD_US = 40_000      # 25 fps
SLOT_PERIOD_US = 400_000      # 400 ms per tone slot
ONSET_OFFSET_US = 40_000      # 40 ms silence before each tone onset
WARMUP_US = 18_000_000        # post-SR convergence (after WebRTC's final sync step)
MAX_ABS_OFFSET_US = 40_000    # M4 A/V sync offset limit
MAX_ABS_DRIFT_US = 20_000     # M4 A/V drift limit
MIN_CAMERA_FRAMES = 40
MIN_DISPLAY_FRAMES = 25
MIN_TONES = 10
MIN_SYNC_PAIRS = 6
MAX_PAIR_SOURCE_GAP_US = 160_000  # nearest video frame within 4 frames


def is_leaked_candidate(candidate):
    """True when an ICE candidate exposes a non-loopback host IP or .local mDNS name."""
    parts = candidate.split()
    if len(parts) < 5:
        return True
    addr = parts[4]
    if addr.endswith('.local'):
        return True
    return addr not in ('127.0.0.1', '::1')


def check_ungranted_ice(ice):
    """Decision 2026-12-13 (g): ungranted ICE completes with 0 LAN-IP / .local leaks."""
    if not isinstance(ice, dict):
        return False, {'error': 'missing ice'}
    cands = ice.get('candidates', [])
    leaked = [c for c in cands if is_leaked_candidate(c)]
    rules = {
        'complete': ice.get('state') == 'complete',
        'no_lan_or_mdns_leak': not leaked,
    }
    return all(rules.values()), {'rules': rules, 'state': ice.get('state'),
                                 'candidates': cands, 'leaked': leaked}


def judge_ungranted(result):
    """Decision 2026-12-13 (g): ungranted page denies permissions and completes
    ICE gathering with zero LAN-IP / mDNS leaks."""
    if not isinstance(result, dict) or 'error' in result:
        return False, {'error': result}
    perms = result.get('perms') or {}
    ice_ok, ice_detail = check_ungranted_ice(result.get('ice'))
    rules = {
        'mic_not_granted': perms.get('mic') in ('prompt', 'denied'),
        'cam_not_granted': perms.get('cam') in ('prompt', 'denied'),
        'ice': ice_ok,
    }
    return all(rules.values()), {'rules': rules, 'perms': perms, 'ice': ice_detail}


def judge_revoke(result):
    """Decision 2026-12-13 (g): permissions are granted only for the active
    document grant, returning denied/prompt after RevokeGrants and after
    navigation, with zero LAN-IP / mDNS leaks on subsequent ICE gathering."""
    if not isinstance(result, dict) or 'error' in result:
        return False, {'error': result}
    def both_granted(p):
        return isinstance(p, dict) and p.get('mic') == 'granted' and p.get('cam') == 'granted'
    def both_ungranted(p):
        return (isinstance(p, dict) and
                p.get('mic') in ('prompt', 'denied') and
                p.get('cam') in ('prompt', 'denied'))
    ice_rev_ok, ice_rev = check_ungranted_ice(result.get('ice_after_revoke'))
    ice_nav_ok, ice_nav = check_ungranted_ice(result.get('ice_after_nav'))
    rules = {
        'before_ungranted': both_ungranted(result.get('before')),
        'granted': both_granted(result.get('granted')),
        'after_revoke_ungranted': both_ungranted(result.get('after_revoke')),
        'ice_after_revoke': ice_rev_ok,
        'regranted': both_granted(result.get('regranted')),
        'after_nav_ungranted': both_ungranted(result.get('after_nav')),
        'ice_after_nav': ice_nav_ok,
    }
    return all(rules.values()), {
        'rules': rules,
        'before': result.get('before'),
        'granted': result.get('granted'),
        'after_revoke': result.get('after_revoke'),
        'regranted': result.get('regranted'),
        'after_nav': result.get('after_nav'),
        'ice_after_revoke': ice_rev,
        'ice_after_nav': ice_nav,
    }


def expand_ranges(ranges):
    """Expand losslessly packed ascending runs [[a, b], ...] to frame numbers."""
    out = []
    for pair in ranges:
        if not isinstance(pair, list) or len(pair) != 2 or pair[1] < pair[0]:
            raise ValueError(f'invalid range: {pair}')
        out.extend(range(pair[0], pair[1] + 1))
    return out


def extract_video_numbers(result):
    if 'video_ranges' in result:
        return expand_ranges(result['video_ranges'])
    return result.get('video_numbers', [])


def dedupe_consecutive(numbers):
    """Collapse adjacent duplicate frame numbers while preserving order."""
    out = []
    for n in numbers:
        if not out or out[-1] != n:
            out.append(n)
    return out


def check_video_order(numbers, min_distinct):
    """Numbered frames arrive strictly increasing (drops allowed, no reordering)."""
    distinct = dedupe_consecutive(numbers)
    in_order = all(b > a for a, b in zip(distinct, distinct[1:]))
    reordered = [(a, b) for a, b in zip(distinct, distinct[1:]) if b <= a]
    ok = bool(distinct) and in_order and len(distinct) >= min_distinct
    return ok, {
        'raw_count': len(numbers),
        'distinct_count': len(distinct),
        'first': distinct[0] if distinct else None,
        'last': distinct[-1] if distinct else None,
        'in_order': in_order,
        'reordered': reordered[:5],
        'min_distinct': min_distinct,
    }


def check_tone_order(tones, min_tones=MIN_TONES):
    """Numbered tones 1..8 arrive in cycle order without reordering."""
    valid = all(isinstance(t, int) and 1 <= t <= 8 for t in tones)
    in_order = all(b == (a % 8) + 1 for a, b in zip(tones, tones[1:]))
    reordered = [(a, b) for a, b in zip(tones, tones[1:]) if b != (a % 8) + 1]
    all_eight = set(tones) == set(range(1, 9))
    ok = valid and in_order and len(tones) >= min_tones and all_eight
    return ok, {
        'count': len(tones),
        'tones': tones,
        'in_order': in_order,
        'reordered': reordered[:5],
        'all_eight': all_eight,
        'min_tones': min_tones,
    }


def join_first_tone(onsets):
    """The onsets without a break in the first tone of a call, and how long after the
    first onset the tone came back, or None.

    About one call in ten starts like that, with 0.3.4 too: the receiver has played what
    it had before more arrives. The first tone is then heard twice within its own slot.
    It happens once and nowhere else, so any other repeat stays a failure.
    """
    if len(onsets) > 1 and onsets[0][0] == onsets[1][0]:
        after = onsets[1][1] - onsets[0][1]
        if 0 < after < SLOT_PERIOD_US - ONSET_OFFSET_US:
            return onsets[1:], after
    return onsets, None


def assign_tone_slots(onsets, video_anchors):
    """Map each far-side audio onset (tone, recv_us) to its source slot index m.

    Video anchors [frame_n, recv_us] give the approximate timeline origin
    t0_est = median(recv_us - frame_n * FRAME_PERIOD_US). Because an 8-tone
    cycle spans 3.2 s, the slot m with (m % 8) + 1 == tone nearest to
    recv_us - t0_est is unambiguous within +-1.6 s.
    """
    if not onsets or not video_anchors:
        return []
    t0_est = statistics.median(recv - n * FRAME_PERIOD_US for n, recv in video_anchors)
    assigned = []
    for tone, recv_us in onsets:
        est_src = recv_us - t0_est
        best_m, best_err = None, None
        for cycle in range(0, 15):
            m = cycle * 8 + (tone - 1)
            src_us = m * SLOT_PERIOD_US + ONSET_OFFSET_US
            err = abs(src_us - est_src)
            if best_err is None or err < best_err:
                best_m, best_err = m, err
        assigned.append((best_m, tone, recv_us))
    return assigned


def fit_line(offsets):
    """The change along the best straight line, and what the line leaves unexplained."""
    middle = statistics.fmean(slot for slot, _ in offsets)
    mean = statistics.fmean(value for _, value in offsets)
    slope = (sum((slot - middle) * (value - mean) for slot, value in offsets) /
             sum((slot - middle) ** 2 for slot, _ in offsets))
    return (slope * (offsets[-1][0] - offsets[0][0]),
            sum((value - mean - slope * (slot - middle)) ** 2 for slot, value in offsets))


def spread(values):
    mean = statistics.fmean(values)
    return sum((v - mean) ** 2 for v in values)


def fit_step(values):
    """The best single jump between two constant levels: where the second level begins,
    and what the jump leaves unexplained."""
    def error(at):
        return spread(values[:at]) + spread(values[at:])
    at = min(range(1, len(values)), key=error)
    return at, error(at)


def drift_change(offsets):
    """How far audio and video move apart over all pairs, and whether they do it gradually.
    Each pair is its slot in the source and its offset. Slots can be missing.

    Good runs jump by about 10 ms from pair to pair, and WebRTC often corrects the sync
    once more by 15 to 20 ms, in one step. A drift is gradual instead. So when a line
    explains the pairs better than one step does, the change is what the line covers.
    Otherwise it is the distance between the two levels or between the medians of the
    first and the last third, whichever is larger.
    """
    values = [value for _, value in offsets]
    change, line_error = fit_line(offsets)
    at, error = fit_step(values)
    if line_error <= error:
        return change, True
    third = len(values) // 3
    changes = [statistics.median(last) - statistics.median(first) for first, last in (
        (values[:at], values[at:]), (values[:third], values[-third:]))]
    return max(changes, key=abs), False


def cue_statistics(offsets):
    """M4 cue statistics (tools/guest_test_support/media/numbered_av.py) for few pairs."""
    width = min(10, max(1, len(offsets) // 4))
    first = statistics.median(v for _, v in offsets[:width])
    last = statistics.median(v for _, v in offsets[-width:])
    change, gradual = drift_change(offsets)
    return {
        'pairs': len(offsets),
        'max_abs_offset_us': max(abs(v) for _, v in offsets),
        'first_offset_us': round(first, 1),
        'last_offset_us': round(last, 1),
        'drift_change_us': round(change, 1),
        'gradual': gradual,
        'offsets_us': [round(v, 1) for _, v in offsets],
    }


def check_av_sync(video_anchors, onsets, warmup_us=WARMUP_US, sync_ready_us=None):
    """Pair each post-convergence audio tone onset with the nearest video frame
    in source time and check M4 A/V sync limits. When |sync_ready_us| is
    reported (post-RTCP-SR settling time from pc2.getStats()), steady-state
    begins at |sync_ready_us|; otherwise |warmup_us| after the first cue."""
    assigned = assign_tone_slots(onsets, video_anchors)
    if not assigned or not video_anchors:
        return False, {'error': 'missing video anchors or audio onsets'}
    slots = [m for m, _, _ in assigned]
    slots_increasing = all(b > a for a, b in zip(slots, slots[1:]))
    if not slots_increasing:
        return False, {'error': 'audio slots out of order', 'rules': {'slots_increasing': False},
                       'slots': slots}
    first_src = assigned[0][0] * SLOT_PERIOD_US + ONSET_OFFSET_US
    all_pairs = []
    steady_pairs = []
    for m, tone, audio_recv in assigned:
        audio_src = m * SLOT_PERIOD_US + ONSET_OFFSET_US
        nearest = min(video_anchors, key=lambda v: abs(v[0] * FRAME_PERIOD_US - audio_src))
        v_n, v_recv = nearest
        v_src = v_n * FRAME_PERIOD_US
        if abs(v_src - audio_src) > MAX_PAIR_SOURCE_GAP_US:
            continue
        # Positive offset means video arrived later than audio relative to source time.
        offset_us = (v_recv - v_src) - (audio_recv - audio_src)
        all_pairs.append((m, offset_us))
        in_steady = (audio_recv >= sync_ready_us if sync_ready_us is not None
                     else audio_src >= first_src + warmup_us)
        if in_steady:
            steady_pairs.append((m, offset_us))
    if len(steady_pairs) < MIN_SYNC_PAIRS:
        return False, {
            'error': 'too few steady pairs',
            'all_pairs': len(all_pairs),
            'steady_pairs': len(steady_pairs),
            'all_offsets_us': [round(v, 1) for _, v in all_pairs],
        }
    stats = cue_statistics(steady_pairs)
    rules = {
        'slots_increasing': True,
        'enough_pairs': stats['pairs'] >= MIN_SYNC_PAIRS,
        'max_abs_offset': stats['max_abs_offset_us'] <= MAX_ABS_OFFSET_US,
        'drift_change': abs(stats['drift_change_us']) <= MAX_ABS_DRIFT_US,
    }
    return all(rules.values()), {'rules': rules, 'stats': stats,
                                 'all_offsets_us': [round(v, 1) for _, v in all_pairs]}


def check_webrtc_stats(stats, expect_audio):
    """Verify RTCPeerConnection connected and decoded RTP media on the far side."""
    if not isinstance(stats, dict):
        return False, {'error': 'missing stats'}
    ice_ok = stats.get('ice') in ('connected', 'completed')
    v = stats.get('video') or {}
    video_ok = v.get('framesDecoded', 0) > 0 and v.get('bytesReceived', 0) > 0
    rules = {'ice': ice_ok, 'video_rtp': video_ok}
    if expect_audio:
        a = stats.get('audio') or {}
        rules['audio_rtp'] = a.get('bytesReceived', 0) > 0 and a.get('packetsReceived', 0) > 0
    return all(rules.values()), {'rules': rules, 'stats': stats}


def judge_av(result):
    """Full pass rules for the microphone + camera WebRTC loopback case."""
    if not isinstance(result, dict) or 'error' in result:
        return False, {'error': result}
    stats_ok, stats_detail = check_webrtc_stats(result.get('stats'), expect_audio=True)
    video_ok, video_detail = check_video_order(extract_video_numbers(result), MIN_CAMERA_FRAMES)
    onsets, first_tone_break_us = join_first_tone(result.get('onsets', []))
    tones_ok, tones_detail = check_tone_order([tone for tone, _ in onsets], MIN_TONES)
    tones_detail['first_tone_break_us'] = first_tone_break_us
    sync_ok, sync_detail = check_av_sync(
        result.get('video_anchors', []),
        onsets,
        sync_ready_us=result.get('sync_ready_us'),
    )
    rules = {
        'webrtc': stats_ok,
        'camera_order': video_ok,
        'tone_order': tones_ok,
        'av_sync': sync_ok,
    }
    return all(rules.values()), {
        'rules': rules,
        'webrtc': stats_detail,
        'camera': video_detail,
        'tones': tones_detail,
        'av_sync': sync_detail,
        'audio_rate': result.get('audio_rate'),
        'audio_chunks': result.get('audio_chunks'),
    }


def judge_display(result):
    """Full pass rules for the display video WebRTC loopback case."""
    if not isinstance(result, dict) or 'error' in result:
        return False, {'error': result}
    stats_ok, stats_detail = check_webrtc_stats(result.get('stats'), expect_audio=False)
    video_ok, video_detail = check_video_order(extract_video_numbers(result), MIN_DISPLAY_FRAMES)
    sizes = result.get('video_sizes', [])
    rules = {
        'webrtc': stats_ok,
        'display_order': video_ok,
        'has_sizes': bool(sizes),
    }
    return all(rules.values()), {
        'rules': rules,
        'webrtc': stats_detail,
        'display': video_detail,
        'sizes': sizes,
    }
