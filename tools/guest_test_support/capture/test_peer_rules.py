# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import unittest

import peer_rules as r


def make_av_result(offset_us=0, drift_per_slot_us=0, drop_video_every=None,
                   swap_video=False, swap_tone=False, base_us=5_000_000):
    frames = [n for n in range(1, 606) if not (drop_video_every and n % drop_video_every == 0)]
    if swap_video:
        frames[20], frames[21] = frames[21], frames[20]
    anchors = [
        [n, int(base_us + n * r.FRAME_PERIOD_US + offset_us + (n / 10.0) * drift_per_slot_us)]
        for n in frames[::5]
    ]
    onsets = []
    for m in range(60):
        tone = (m % 8) + 1
        src = m * r.SLOT_PERIOD_US + r.ONSET_OFFSET_US
        onsets.append([tone, base_us + src])
    if swap_tone:
        onsets[5][0], onsets[6][0] = onsets[6][0], onsets[5][0]
    return {
        'mode': 'av',
        'stats': {
            'ice': 'connected',
            'video': {'bytesReceived': 50000, 'packetsReceived': 100, 'framesDecoded': len(frames)},
            'audio': {'bytesReceived': 20000, 'packetsReceived': 300, 'totalSamplesReceived': 384000},
        },
        'video_numbers': frames,
        'video_sizes': ['320x180'],
        'video_anchors': anchors,
        'audio_rate': 48000,
        'audio_chunks': 700,
        'onsets': onsets,
    }


class VideoOrderTests(unittest.TestCase):
    def test_in_order_with_drops_and_dupes_passes(self):
        ok, d = r.check_video_order([1, 2, 2, 5, 8, 9, 12], min_distinct=5)
        self.assertTrue(ok, d)
        self.assertEqual(6, d['distinct_count'])

    def test_reordered_frame_fails(self):
        ok, d = r.check_video_order([1, 2, 4, 3, 5, 6], min_distinct=5)
        self.assertFalse(ok)
        self.assertEqual([(4, 3)], d['reordered'])

    def test_too_few_frames_fails(self):
        self.assertFalse(r.check_video_order([1, 2, 3], min_distinct=5)[0])

    def test_expand_ranges_preserves_drops_and_reordering(self):
        self.assertEqual([1, 2, 3, 5, 6], r.expand_ranges([[1, 3], [5, 6]]))
        self.assertEqual([1, 2, 4, 3, 5], r.expand_ranges([[1, 2], [4, 4], [3, 3], [5, 5]]))
        self.assertFalse(r.check_video_order(r.expand_ranges([[1, 2], [4, 4], [3, 3], [5, 10]]), 5)[0])


class ToneOrderTests(unittest.TestCase):
    def test_cycle_passes(self):
        tones = [((i % 8) + 1) for i in range(12)]
        ok, d = r.check_tone_order(tones)
        self.assertTrue(ok, d)

    def test_reordered_tone_fails(self):
        tones = [1, 2, 3, 5, 4, 6, 7, 8, 1, 2]
        ok, d = r.check_tone_order(tones)
        self.assertFalse(ok)
        self.assertFalse(d['in_order'])

    def test_missing_tone_cycle_fails(self):
        self.assertFalse(r.check_tone_order([1, 2, 3, 4, 5, 6, 7])[0])


class AvSyncTests(unittest.TestCase):
    def test_clean_av_passes(self):
        ok, d = r.judge_av(make_av_result(offset_us=12_000, drop_video_every=7))
        self.assertTrue(ok, d)
        self.assertEqual(12_000, d['av_sync']['stats']['max_abs_offset_us'])

    def test_offset_over_40ms_fails(self):
        ok, d = r.judge_av(make_av_result(offset_us=40_001))
        self.assertFalse(ok)
        self.assertFalse(d['av_sync']['rules']['max_abs_offset'])

    def test_offset_at_40ms_passes(self):
        ok, d = r.judge_av(make_av_result(offset_us=-40_000))
        self.assertTrue(ok, d)

    def test_drift_over_20ms_fails(self):
        # Slots 45..59 (post-18s warmup): offsets stay within +-40 ms while drift > 20 ms.
        ok, d = r.judge_av(make_av_result(offset_us=-115_000, drift_per_slot_us=2500))
        self.assertFalse(ok)
        self.assertFalse(d['av_sync']['rules']['drift_change'])

    def test_reordered_video_or_tone_fails(self):
        self.assertFalse(r.judge_av(make_av_result(swap_video=True))[0])
        self.assertFalse(r.judge_av(make_av_result(swap_tone=True))[0])

    def test_sync_ready_us_gates_steady_window(self):
        res = make_av_result(offset_us=5_000)
        # Early pre-convergence offsets (first 10 slots) are large; post-sync_ready_us are clean.
        for i in range(10):
            res['onsets'][i][1] += 80_000
        res['sync_ready_us'] = res['onsets'][45][1]
        ok, d = r.judge_av(res)
        self.assertTrue(ok, d)
        self.assertEqual(15, d['av_sync']['stats']['pairs'])

    def test_zero_rtp_stats_fails(self):
        res = make_av_result()
        res['stats']['video']['framesDecoded'] = 0
        self.assertFalse(r.judge_av(res)[0])


class DisplayTests(unittest.TestCase):
    def test_display_passes_with_drops(self):
        res = {
            'mode': 'display',
            'stats': {'ice': 'completed', 'video': {'bytesReceived': 10000, 'framesDecoded': 40}},
            'video_numbers': list(range(1, 100, 2)),
            'video_sizes': ['320x180', '480x272'],
        }
        ok, d = r.judge_display(res)
        self.assertTrue(ok, d)

    def test_display_reordered_fails(self):
        res = {
            'mode': 'display',
            'stats': {'ice': 'connected', 'video': {'bytesReceived': 10000, 'framesDecoded': 40}},
            'video_numbers': [1, 2, 3, 5, 4] + list(range(6, 40)),
            'video_sizes': ['320x180'],
        }
        self.assertFalse(r.judge_display(res)[0])


class DecisionGTests(unittest.TestCase):
    def test_ungranted_complete_with_no_lan_or_mdns_passes(self):
        res = {'perms': {'mic': 'prompt', 'cam': 'prompt'},
               'ice': {'state': 'complete', 'candidates': []}}
        self.assertTrue(r.judge_ungranted(res)[0])
        res_lo = {'perms': {'mic': 'denied', 'cam': 'prompt'},
                  'ice': {'state': 'complete',
                          'candidates': ['candidate:1 1 udp 1 127.0.0.1 5000 typ host']}}
        self.assertTrue(r.judge_ungranted(res_lo)[0])

    def test_ungranted_lan_ip_or_mdns_or_incomplete_fails(self):
        lan = {'perms': {'mic': 'prompt', 'cam': 'prompt'},
               'ice': {'state': 'complete',
                       'candidates': ['candidate:1 1 udp 1 192.168.1.5 5000 typ host']}}
        self.assertFalse(r.judge_ungranted(lan)[0])
        mdns = {'perms': {'mic': 'prompt', 'cam': 'prompt'},
                'ice': {'state': 'complete',
                        'candidates': ['candidate:1 1 udp 1 abc.local 5000 typ host']}}
        self.assertFalse(r.judge_ungranted(mdns)[0])
        hung = {'perms': {'mic': 'prompt', 'cam': 'prompt'},
                'ice': {'state': 'gathering', 'candidates': []}}
        self.assertFalse(r.judge_ungranted(hung)[0])

    def test_revoke_and_navigate_lifecycle(self):
        good = {
            'before': {'mic': 'prompt', 'cam': 'prompt'},
            'granted': {'mic': 'granted', 'cam': 'granted'},
            'after_revoke': {'mic': 'prompt', 'cam': 'prompt'},
            'ice_after_revoke': {'state': 'complete', 'candidates': []},
            'regranted': {'mic': 'granted', 'cam': 'granted'},
            'after_nav': {'mic': 'prompt', 'cam': 'prompt'},
            'ice_after_nav': {'state': 'complete', 'candidates': []},
        }
        self.assertTrue(r.judge_revoke(good)[0])
        stale = dict(good, after_revoke={'mic': 'granted', 'cam': 'prompt'})
        self.assertFalse(r.judge_revoke(stale)[0])
        stale_nav = dict(good, after_nav={'mic': 'prompt', 'cam': 'granted'})
        self.assertFalse(r.judge_revoke(stale_nav)[0])


if __name__ == '__main__':
    unittest.main()
