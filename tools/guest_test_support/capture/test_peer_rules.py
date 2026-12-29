# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import statistics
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


# Offsets in us of the settled pairs of real runs in which nothing drifted. Most have
# one step, the last sync correction of WebRTC, and all jump from pair to pair.
RECORDED = [
    # The first Release run of 0.2.1, refused by the rule of that time.
    [-14567, -8567, -17467, -11888, -5367, 233, 6833,
     13233, 3433, 10033, 233, 7312, 13133, 3733],
    [-14129, -23108, -17208, -10908, -20108, 1492,
     7892, -1329, 4292, -5108, 1592, 7992, -1208],
    [-8988, -3567, -14067, -5567, -16167, 5633, 12254,
     1912, 8612, -367, 5833, 12533, 2033, 9033],
    [-4329, -13608, -7708, -17208, -11008, 10892,
     1892, 7671, 14392, 5292, 10292, 1592, 7492],
    [-3829, -13808, -7208, -17108, -10708, -4908,
     -13808, -7229, -16708, -10608, -4408, 3592, 8292],
    [-1067, -11246, -5088, -14288, -7667, -1467, -11067,
     -4867, -14067, -7646, 13812, 4512, 10933, 1333],
    [-17708, -11308, -5308, -14408, -8308, -17429,
     -11508, -20708, -14608, -8308, -17608, -11508, -20708],
    [-8067, -17267, -11267, -20667, -14367, -8088,
     -17367, -11067, -20667, -14267, -8267, -17367, -11267],
    [-15804, -9504, -19104, -12804, -22204, -16325, -9404,
     -19904, -12704, -21504, -16404, -9304, -20204, -13025],
]
# Its two levels are 22 ms apart, which is over the limit.
RECORDED_STEP = [-21717, -14717, 5883, -2917, 3683, -5396,
                 -138, 5062, -3017, 3583, -5817, 10383, 17083]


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

    @staticmethod
    def drift(offsets):
        stats = r.cue_statistics(list(enumerate(offsets)))
        return abs(stats['drift_change_us']), stats['gradual']

    def test_recorded_runs_have_no_drift(self):
        for offsets in RECORDED:
            with self.subTest(offsets=offsets):
                change, gradual = self.drift(offsets)
                self.assertFalse(gradual)
                self.assertLessEqual(change, r.MAX_ABS_DRIFT_US)

    def test_steady_drift_is_measured_over_all_pairs(self):
        for pairs in (6, 13, 14, 40):
            for sign in (1, -1):
                for change, over in ((19_900, False), (20_100, True)):
                    with self.subTest(pairs=pairs, change=sign * change):
                        measured, gradual = self.drift(
                            [5_000 + sign * change * i / (pairs - 1) for i in range(pairs)])
                        self.assertTrue(gradual)
                        self.assertAlmostEqual(change, measured, delta=1)
                        self.assertEqual(over, measured > r.MAX_ABS_DRIFT_US)

    def test_drift_is_found_below_recorded_jumps(self):
        # What is left of each run without its step, turned to every start.
        found = {0: [], 22_000: [], 30_000: []}
        for offsets in RECORDED:
            at, _ = r.fit_step(offsets)
            levels = [statistics.fmean(offsets[:at]), statistics.fmean(offsets[at:])]
            jumps = [v - levels[i >= at] for i, v in enumerate(offsets)]
            for turn in range(len(jumps)):
                turned = jumps[turn:] + jumps[:turn]
                for change, results in found.items():
                    for sign in (1, -1):
                        measured, _ = self.drift([v + sign * change * i / (len(jumps) - 1)
                                                  for i, v in enumerate(turned)])
                        results.append(measured > r.MAX_ABS_DRIFT_US)
        rates = {change: statistics.fmean(results) for change, results in found.items()}
        self.assertEqual(0, rates[0])
        # The medians of three pairs at each end found 37 and 95 percent of these.
        self.assertGreater(rates[22_000], 0.6)
        self.assertGreater(rates[30_000], 0.98)

    def test_a_step_is_measured_wherever_it_is(self):
        for pairs, at in [(14, at) for at in range(1, 14)] + [(6, 1), (6, 5)]:
            for size, over in ((19_900, False), (22_000, True)):
                with self.subTest(pairs=pairs, at=at, size=size):
                    change, gradual = self.drift([-size / 2] * at + [size / 2] * (pairs - at))
                    self.assertFalse(gradual)
                    self.assertEqual(size, change)
                    self.assertEqual(over, change > r.MAX_ABS_DRIFT_US)
        change, _ = self.drift(RECORDED_STEP)
        self.assertGreater(change, r.MAX_ABS_DRIFT_US)

    def test_repeated_slots_fail(self):
        ok, d = r.check_av_sync([[481, 19_240_000]], [[1, 19_240_000 + 40_000 * i] for i in range(6)],
                                sync_ready_us=19_000_000)
        self.assertFalse(ok)
        self.assertFalse(d['rules']['slots_increasing'])

    def test_drift_is_measured_in_source_time(self):
        # Pairs without a video frame nearby are left out.
        slots = [45, 46, 47, 57, 58, 59]
        for change, over in ((19_900, False), (21_000, True)):
            stats = r.cue_statistics([(m, change * (m - 52) / 14) for m in slots])
            self.assertTrue(stats['gradual'])
            self.assertAlmostEqual(change, stats['drift_change_us'], delta=1)
            self.assertEqual(over, stats['drift_change_us'] > r.MAX_ABS_DRIFT_US)

    def test_reordered_video_or_tone_fails(self):
        self.assertFalse(r.judge_av(make_av_result(swap_video=True))[0])
        self.assertFalse(r.judge_av(make_av_result(swap_tone=True))[0])

    def test_only_the_first_tone_can_have_a_break(self):
        def heard_again(at, *after):
            res = make_av_result()
            tone, start = res['onsets'][at]
            res['onsets'][at + 1:at + 1] = [[tone, start + us] for us in after]
            ok, d = r.judge_av(res)
            return ok, d['tones']['first_tone_break_us']
        self.assertEqual((True, None), heard_again(0))
        # As recorded with 0.3.4 and 0.3.5.
        self.assertEqual((True, 33_696), heard_again(0, 33_696))
        self.assertEqual((True, 94_300), heard_again(0, 94_300))
        self.assertEqual((False, 40_000), heard_again(0, 40_000, 90_000))
        # That is as long as the tone itself, so it is another one.
        self.assertEqual((False, None), heard_again(0, 360_000))
        for at in (1, 2, 30, 59):
            self.assertEqual((False, None), heard_again(at, 94_300))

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
