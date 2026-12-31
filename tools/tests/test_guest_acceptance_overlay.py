# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import copy
import math
import sys
import unittest
from array import array
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from guest_test_support.recording.verify_overlay import verify_gaps, verify_timeline
from guest_test_support.media import client as media_client
from guest_test_support.recording import run, verify_overlay


class PageMarkerTest(unittest.TestCase):
    # Numbers of real pictures: unpainted, before and after the first effect.
    BLANK, READY, STARTED = 16777215, 3655, 224839

    def test_only_pictures_with_the_marker_count(self):
        self.assertFalse(run.shows_marker(self.BLANK))
        self.assertFalse(run.shows_marker(0))
        self.assertTrue(run.shows_marker(self.READY))
        self.assertTrue(run.shows_marker(self.STARTED))

    def scenario(self, *arrivals):
        """A driver whose consumer sends one more event each time it is asked."""
        client = object.__new__(media_client.Client)
        client.events = []
        arrivals = iter(arrivals)
        client.pump = lambda timeout: client.events.extend([event] if (event := next(arrivals, None)) else [])
        return run.Scenario(client)

    def picture(self, number):
        return dict(event='recorded-picture', number=number)

    def test_the_driver_waits_past_blank_pictures(self):
        ready = dict(event='title', title='ready')
        for arrivals in ([self.picture(self.BLANK), ready, self.picture(self.BLANK), self.picture(self.READY)],
                         [self.picture(self.BLANK), self.picture(self.READY), ready]):
            scenario = self.scenario(*arrivals, dict(event='later'))
            scenario.wait_for_page()
            self.assertEqual(scenario.client.events, arrivals)

    def test_a_page_that_stays_blank_is_named(self):
        scenario = self.scenario(dict(event='title', title='ready'), *[self.picture(self.BLANK)] * 5)
        with patch.object(media_client.time, 'monotonic', side_effect=range(200)), \
             self.assertRaisesRegex(AssertionError, 'the page stays blank'):
            scenario.wait_for_page()


class OverlayDecodeTest(unittest.TestCase):
    def decode(self, markers):
        video = dict(streams=[dict(codec_name='h264', pix_fmt='gbrp', time_base='1/1000')],
                     frames=[dict(pts=index) for index in range(len(markers))])
        audio = dict(streams=[dict(codec_name='pcm_f32le', sample_rate='48000', channels=2,
                                   start_pts=0, time_base='1/1000')])
        raw = bytearray(verify_overlay.MARKER_STRIDE * len(markers))
        for index, values in enumerate(markers):
            if values is not None:
                for byte, value in enumerate((0xd3, *values)):
                    for bit in range(8):
                        offset = index * verify_overlay.MARKER_STRIDE + 4 * (8 * byte + bit) + 2
                        raw[offset] = 255 if value & (1 << bit) else 0
        with patch.object(verify_overlay, 'probe', side_effect=[video, audio]), \
             patch.object(verify_overlay, 'decode', side_effect=[raw, bytes(8)]):
            return verify_overlay.decode_media(Path('recording.mkv'))[0]

    def test_blank_startup_picture_precedes_fixture_admission(self):
        initial, effect = (0, 0, 0, 0), (1, 40, 50, 1)
        self.assertEqual(self.decode([None, initial, effect]), [(1000, initial), (2000, effect)])

    def test_missing_admitted_picture_marker_is_rejected(self):
        initial, effect = (0, 0, 0, 0), (1, 40, 50, 1)
        for markers in ([None, initial, None, effect], [None, initial, effect, None]):
            with self.subTest(markers=markers), self.assertRaisesRegex(ValueError, 'page marker'):
                self.decode(markers)


    def test_marker_carries_the_page_counter(self):
        pixels = bytearray(verify_overlay.MARKER_STRIDE)
        for byte, value in enumerate((0xd3, 9, 40, 50, 1, 200)):
            for bit in range(8):
                pixels[4 * (8 * byte + bit) + 2] = 255 if value & (1 << bit) else 0
        self.assertEqual(verify_overlay.marker(pixels), ((9, 40, 50, 1), 200))
        self.assertIsNone(verify_overlay.marker(bytes(verify_overlay.MARKER_STRIDE)))


# Sound minus picture in ms for tones 1 to 9, as this check measured them, then
# in 10 ms blocks, on 2026-12-31 in the 39 of 40 runs that it accepted. The page counter advanced
# by one for each display frame in all of them.
ACCEPTED_RUNS = (
    (11, 4, 17, 8, 7, 11, 10, 0, 11), (1, 10, 15, 5, 5, 7, 11, 0, 11), (17, 6, 20, 1, 1, 3, 7, 3, 3),
    (6, 9, 19, 0, 6, 9, 9, 5, 5), (14, 5, 18, 8, 4, 7, 10, -1, 1), (10, 12, 15, 5, 2, 5, 9, 4, 4),
    (5, 8, 19, 8, 8, 11, 4, 1, 12), (9, 12, 16, 6, 3, 6, 8, 5, 6), (12, 12, 16, 7, 3, 5, 9, 6, 6),
    (2, 11, 16, 6, 7, 9, 2, 9, 9), (11, 11, 15, 5, 5, 8, 11, 1, 2), (8, 7, 21, 1, 11, 7, 3, 5, 4),
    (6, 12, 17, 7, 7, 9, 3, 10, 9), (11, 11, 25, 8, 8, 11, 4, 5, 5), (9, 9, 23, 2, 2, 4, 8, 5, 6),
    (2, 13, 16, 6, 3, 6, 6, 6, 6), (-9, -8, 5, -15, -15, -12, -9, -13, -12),
    (-9, -9, 4, -16, -16, -13, -14, -13, -13), (11, 11, 14, 5, 2, 4, 8, 4, 4),
    (15, 5, 20, 0, 7, 8, 2, 2, 2), (3, 9, 21, -1, 10, 3, 6, 3, 3), (4, 11, 14, 4, 11, 8, 8, 3, 4),
    (5, 6, 19, 8, 8, 2, 4, 2, 2), (9, 9, 23, 3, 4, 7, 9, 6, 6), (2, 11, 25, 6, 6, 8, 11, 11, 12),
    (7, 7, 21, 1, 11, 7, 8, 3, 4), (4, 8, 18, 9, 8, 11, 4, 1, 1), (7, 7, 21, 1, 1, 3, 6, 4, 4),
    (2, 9, 20, 0, 0, 19, 5, 2, 3), (13, 13, 16, 6, 6, 9, 11, 3, 2),
    (-9, -6, -3, -12, -15, -12, -13, -12, -13), (6, 7, 20, 0, 10, 3, 3, 2, 2),
    (2, 12, 15, 6, 2, 5, 8, 5, 6), (12, 6, 20, -1, 6, 10, 3, 3, 2), (8, 11, 15, 5, 2, 5, 8, 4, 4),
    (12, 5, 19, 9, 6, 9, 12, 2, 11), (5, 9, 19, 0, 6, 9, 10, 5, 5), (7, 7, 21, 2, 2, 4, 7, 4, 3),
    (11, 11, 15, 5, 5, 7, 11, 0, 8),
)
# The run that turned a release round red: the page caught up by one frame
# between tones 5 and 6.
CAUGHT_UP_RUN = (-14, -10, 7, -3, -3, 10, 2, 10, 10)


def offsets_us(milliseconds):
    return {stage: value * 1000 for stage, value in enumerate(milliseconds, 1)}


class PageFrameTest(unittest.TestCase):
    def shown(self, steps, counter=250):
        """Pictures from (display frames, page frames) steps, as Chromium rounds its times."""
        shown = [(0, 1_633_675, counter)]
        for index, (display, page) in enumerate(steps, 1):
            _, time, counter = shown[-1]
            shown.append((index, time + display * 16_666, (counter + page) & 255))
        return shown

    def test_steady_pictures_have_no_move_also_across_the_counters_end(self):
        self.assertEqual(verify_overlay.page_frame_moves(self.shown([(1, 1)] * 300)), [])

    def test_a_lost_picture_is_no_move(self):
        self.assertEqual(verify_overlay.page_frame_moves(self.shown([(1, 1), (2, 2), (5, 5)])), [])

    def test_gained_and_lost_page_frames_are_named_by_picture(self):
        self.assertEqual(verify_overlay.page_frame_moves(self.shown([(1, 1), (1, 2), (1, 1), (3, 2)])),
                         [(2, 1), (4, -1)])

    def test_a_counter_that_repeats_or_runs_backwards_is_refused(self):
        for page in (0, -1, -100):
            with self.subTest(page=page), self.assertRaisesRegex(ValueError, 'repeats or runs backwards at picture 2'):
                verify_overlay.page_frame_moves(self.shown([(1, 1), (1, page)]))

    def test_a_display_time_that_does_not_advance_is_refused(self):
        with self.assertRaisesRegex(ValueError, 'display time'):
            verify_overlay.page_frame_moves(self.shown([(1, 1), (0, 1)]))

    def test_counters_join_the_receipts_of_the_same_pictures(self):
        recorded = [dict(index=index, reference_us=1000 + index) for index in range(3)]
        self.assertEqual(verify_overlay.shown_page_frames([(1, 7), (2, 8)], recorded),
                         [(1, 1001, 7), (2, 1002, 8)])
        with self.assertRaisesRegex(ValueError, 'differ in number'):
            verify_overlay.shown_page_frames([(1, 7), (2, 8)], recorded[:2])
        with self.assertRaisesRegex(ValueError, 'picture 2 is missing'):
            verify_overlay.shown_page_frames([(1, 7), (2, 8)], [*recorded[:2], dict(index=3, reference_us=9)])


class OffsetLimitTest(unittest.TestCase):
    def test_accepted_runs_stay_accepted_with_nothing_taken_out(self):
        self.assertEqual(len(ACCEPTED_RUNS), 39)
        for run in ACCEPTED_RUNS:
            with self.subTest(run=run):
                self.assertEqual(verify_overlay.verify_offsets(offsets_us(run), []), 0)

    def test_one_page_frame_is_no_drift(self):
        caught_up = offsets_us(CAUGHT_UP_RUN)
        self.assertEqual(verify_overlay.verify_offsets(caught_up, [(67, 1)]), 1)
        fell_behind = {stage: -value for stage, value in caught_up.items()}
        self.assertEqual(verify_overlay.verify_offsets(fell_behind, [(67, -1)]), -1)

    def test_the_same_move_without_a_page_frame_is_drift(self):
        for moves in ([], [(67, -1)]):
            with self.subTest(moves=moves), self.assertRaisesRegex(ValueError, 'drift'):
                verify_overlay.verify_offsets(offsets_us(CAUGHT_UP_RUN), moves)

    def test_two_page_frames_are_refused_and_named(self):
        level = offsets_us((5,) * 9)
        for moves, named in (([(40, -1), (67, -1)], '1 lost at picture 40, 1 lost at picture 67'),
                             ([(67, -2)], '2 lost at picture 67'), ([(67, 2)], '2 gained at picture 67'),
                             ([(40, -1), (67, 1)], '1 lost at picture 40, 1 gained at picture 67')):
            with self.subTest(moves=moves), self.assertRaisesRegex(ValueError, named):
                verify_overlay.verify_offsets(level, moves)

    def test_sliding_sound_is_refused_with_and_without_a_page_frame(self):
        sliding = [round(25 * stage / 8) for stage in range(9)]
        for direction in (1, -1):
            for gained in (0, 1, -1):
                run = [direction * value + (gained * 17 if stage > 4 else 0)
                       for stage, value in enumerate(sliding)]
                with self.subTest(run=run), self.assertRaisesRegex(ValueError, 'drift'):
                    verify_overlay.verify_offsets(offsets_us(run), [(67, gained)] if gained else [])

    def test_a_picture_with_a_wrong_time_is_refused(self):
        with self.assertRaisesRegex(ValueError, 'drift'):
            verify_overlay.verify_offsets(offsets_us((5,) * 8 + (30,)), [])

    def test_the_offset_limit_stays_on_the_measured_values(self):
        run = (25,) * 5 + (42,) * 4
        with self.assertRaisesRegex(ValueError, 'offset'):
            verify_overlay.verify_offsets(offsets_us(run), [(67, 1)])


def made_up_sound(parts):
    """One channel from (stage or None for silence, samples); the oscillator's phase runs on."""
    sound, phase = array('f'), 0.0
    for stage, count in parts:
        if stage is None:
            sound.extend([0.0] * count)
            continue
        advance = 2 * math.pi * (400 + 200 * stage) / verify_overlay.RATE
        sound.extend(0.25 * math.sin(phase + index * advance) for index in range(count))
        phase += count * advance
    return sound


class ToneStartTest(unittest.TestCase):
    MS = verify_overlay.RATE // 1000
    # Starts at every millisecond of a 10 ms block, and between them.
    PLACES = [20 * MS + place for place in range(0, 10 * MS, MS - 5)]

    def assert_start(self, before, stage, at):
        starts = verify_overlay.tone_starts(made_up_sound([(before, at), (stage, 15 * self.MS)]))
        with self.subTest(before=before, stage=stage, at=at):
            self.assertEqual(list(starts), [stage] if before is None else [before, stage])
            self.assertLess(abs(starts[stage] - at), 2 * self.MS)

    def test_each_tone_is_found_after_silence(self):
        for stage in range(1, 11):
            for at in self.PLACES:
                self.assert_start(None, stage, at)

    def test_each_tone_is_found_straight_after_another_one(self):
        for stage in range(1, 11):
            for before in {(stage + 8) % 10 + 1, stage % 10 + 1}:
                for at in self.PLACES:
                    self.assert_start(before, stage, at)

    def test_a_break_in_a_tone_is_no_new_start(self):
        for at in self.PLACES:
            sound = made_up_sound([(5, at), (None, 80 * self.MS), (5, at), (6, 20 * self.MS)])
            starts = verify_overlay.tone_starts(sound)
            with self.subTest(at=at):
                self.assertEqual(list(starts), [5, 6])
                self.assertLess(starts[5], 2 * self.MS)
                self.assertLess(abs(starts[6] - 2 * at - 80 * self.MS), 2 * self.MS)

    def test_silence_and_other_sounds_are_no_tone(self):
        self.assertEqual(verify_overlay.tone_starts(made_up_sound([(None, 1000)])), {})
        self.assertEqual(verify_overlay.tone_starts(made_up_sound([(0.5, 2000), (3.5, 2000)])), {})


class SlideTest(unittest.TestCase):
    """Sound that slides evenly from its pictures between the first and the last graded tone."""
    def offsets(self, slide_ms, place):
        stages = [10, *range(1, 10)]
        period = 4 * verify_overlay.RATE // 60
        starts = [0] + [index * period + place + round(slide_ms * (index - 1) * verify_overlay.RATE / 8000)
                        for index in range(1, 10)] + [11 * period]
        mono = made_up_sound([(stage, end - start) for stage, start, end in zip(stages, starts, starts[1:])])
        pcm = array('f', (sample for sample in mono for _ in range(verify_overlay.CHANNELS)))
        pictures = [(round(frame * 1_000_000 / 60), (stages[frame // 4], 0, 0, 1)) for frame in range(40)]
        shown = [(frame, 1_000_000 + frame * 16_666, frame) for frame in range(40)]
        return verify_overlay.verify_tones(pictures, pcm, 0, shown)

    def test_19_ms_are_accepted_and_21_ms_refused_at_any_place(self):
        for direction in (1, -1):
            for place in range(0, 480, 53):
                with self.subTest(direction=direction, place=place):
                    self.assertEqual(self.offsets(direction * 19, place)[1], 0)
                    with self.assertRaisesRegex(ValueError, 'drift'):
                        self.offsets(direction * 21, place)


class ToneTest(unittest.TestCase):
    """Nine tones of three pictures each, decoded from PCM; the picture path starts one frame late."""
    FRAME = verify_overlay.RATE // 60

    def recording(self, caught_up_at):
        stages = [10, *range(1, 10)]
        pcm = array('f')
        for index in range(len(stages) * 3 * self.FRAME):
            stage = stages[index // (3 * self.FRAME)]
            sample = 0.25 * math.sin(2 * math.pi * (400 + 200 * stage) * index / verify_overlay.RATE)
            pcm.extend((sample, sample))
        pictures, shown = [(0, (0, 0, 0, 0))], [(0, 1_000_000, 0)]
        for display in range(1, len(stages) * 3 + 1):
            page = display - (0 if display >= caught_up_at else 1)
            stage = stages[min(page // 3, len(stages) - 1)]
            pictures.append((round(display * 1_000_000 / 60), (stage, 0, 0, 1)))
            shown.append((display, 1_000_000 + display * 16_666, page + 1))
        return pictures, pcm, 0, shown

    def test_a_page_that_catches_up_is_measured_and_accepted(self):
        offsets, gained = verify_overlay.verify_tones(*self.recording(caught_up_at=20))
        self.assertEqual(gained, 1)
        self.assertEqual(list(offsets), [10, *range(1, 10)])
        self.assertLess(offsets[1], offsets[9])

    def test_a_steady_page_has_nothing_taken_out(self):
        self.assertEqual(verify_overlay.verify_tones(*self.recording(caught_up_at=1000))[1], 0)

    def test_only_pictures_between_the_graded_tones_count(self):
        pictures, pcm, start, shown = self.recording(caught_up_at=1000)
        shown[1] = (1, shown[1][1], shown[0][2])  # Repeats before the first graded tone.
        self.assertEqual(verify_overlay.verify_tones(pictures, pcm, start, shown)[1], 0)
        shown[20] = (20, shown[20][1], shown[19][2])
        with self.assertRaisesRegex(ValueError, 'repeats'):
            verify_overlay.verify_tones(pictures, pcm, start, shown)


class AudioStartTest(unittest.TestCase):
    def test_the_start_is_rounded_to_a_sample_and_then_to_a_tick(self):
        # Measured with the ffmpeg command of the reference player.
        for offset, start in ((0, 0), (489, 0), (490, 1000), (500, 1000), (130_599, 131_000),
                              (137_489, 137_000), (137_494, 138_000), (137_500, 138_000)):
            with self.subTest(offset=offset):
                self.assertEqual(verify_overlay.audio_start_us(offset), start)


class OverlayTimelineTest(unittest.TestCase):
    def setUp(self):
        self.origin = 100_000
        self.attempts = [
            dict(id=1, capture_us=115_000, view=1, document=2, generation=3,
                 surface=0, kind='pointer', outcome='accepted', point=[40, 50],
                 limit_us=130_000, effect=[1, 40, 50, 1]),
            dict(id=2, capture_us=145_000, view=1, document=2, generation=3,
                 surface=1, kind='pointer', outcome='rejected:popup-surface',
                 point=[40, 50], limit_us=170_000, effect=None),
        ]
        self.events = [
            dict(id=1, capture_us=115_000, time_us=15_000, view=1,
                 document=2, generation=3, surface=0, kind='pointer',
                 outcome='accepted', details=dict(x=40, y=50)),
            dict(id=2, capture_us=145_000, time_us=45_000, view=1,
                 document=2, generation=3, surface=1, kind='pointer',
                 outcome='rejected:popup-surface', details=dict(x=40, y=50)),
        ]
        self.pictures = [(10_000, (0, 0, 0, 0)),
                         (20_000, (1, 40, 50, 1)),
                         (40_000, (1, 40, 50, 1)),
                         (60_000, (1, 40, 50, 1)),
                         (80_000, (1, 40, 50, 1))]

    def verify(self, events):
        return verify_timeline(events, self.attempts, self.pictures, self.origin)

    def test_complete_timeline(self):
        self.assertEqual(self.verify(self.events), 2)

    def test_dropped_rejection_is_red(self):
        with self.assertRaisesRegex(ValueError, 'event IDs'):
            self.verify(self.events[:1])

    def test_timestamp_moved_off_picture_is_red(self):
        changed = copy.deepcopy(self.events)
        changed[0]['time_us'] = 40_000
        with self.assertRaisesRegex(ValueError, 'capture clock'):
            self.verify(changed)

    def test_wrong_outcome_is_red(self):
        changed = copy.deepcopy(self.events)
        changed[1]['outcome'] = 'accepted'
        with self.assertRaisesRegex(ValueError, 'outcome'):
            self.verify(changed)

    def test_wrong_surface_or_coordinates_is_red(self):
        for field, value in [('surface', 1), ('details', {'x': 41, 'y': 50})]:
            with self.subTest(field=field), self.assertRaises(ValueError):
                changed = copy.deepcopy(self.events)
                changed[0][field] = value
                self.verify(changed)

    def test_page_did_not_use_accepted_action(self):
        self.pictures[1] = (20_000, (0, 0, 0, 0))
        with self.assertRaisesRegex(ValueError, 'decoded page effect'):
            self.verify(self.events)


class OverlayGapTest(unittest.TestCase):
    def setUp(self):
        self.gap = dict(sequence=2, reference_us=11_000, frames=480, time_us=10_000,
                        reason='injected-app-omission')
        self.recorder = dict(audio_base_us=1000, audio_admission_base_us=100_000,
                             timestamp_gap_frames=480, audio_frames=1440, audio_gaps=0, video_gaps=0)
        self.pcm = array('f', [0.1] * 960 + [0] * 960 + [0.1] * 960)

    def test_decoded_gap_is_exactly_the_reported_omission(self):
        self.assertEqual(verify_gaps([self.gap], self.pcm, self.recorder, 100_000, 1), 480)

    def test_unreported_gap_is_red(self):
        with self.assertRaisesRegex(ValueError, 'Missing injected PCM gap'):
            verify_gaps([], self.pcm, self.recorder, 100_000, 1)

    def test_reported_gap_with_non_silent_pcm_is_red(self):
        self.pcm[1000] = 0.1
        with self.assertRaisesRegex(ValueError, 'does not decode to silence'):
            verify_gaps([self.gap], self.pcm, self.recorder, 100_000, 1)
