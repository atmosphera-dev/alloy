# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Guest-only unit coverage of the quantization runner's command and oracles."""
import copy
import json
from pathlib import Path
import struct
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import run_reference_audio_quantization as probe


class AudioQuantizationRunnerTests(unittest.TestCase):
    def test_build_selects_matching_configuration_and_real_fixture(self):
        repo = Path('/home/builder/work/alloy/repo')
        for output, config in (('Verify_Alloy', 'verify'), ('Release_Alloy', 'release')):
            command = probe.build_command(repo, repo.parent / 'src/out' / output)
            self.assertEqual(command[:2], [sys.executable, str(repo / 'tools/alloy_build.py')])
            self.assertEqual(command[command.index('--config') + 1], config)
            self.assertEqual(command[command.index('--target') + 1], 'alloy_reference_audio_quantization')
            self.assertGreater(int(command[command.index('--timeout') + 1]), 0)
        for output in (repo.parent / 'src/out/Debug', Path('/foreign/src/out/Verify_Alloy')):
            with self.assertRaises(ValueError):
                probe.build_command(repo, output)

    def test_pcm_oracle_distinguishes_packet_frame_channel_and_one_sample_silence(self):
        exact = probe.expected_pcm('exact')
        self.assertEqual(len(exact), 1440 * 8)
        self.assertEqual(exact[:8], struct.pack('<ff', .125, -.125))
        self.assertEqual(exact[8:16], struct.pack('<ff', .125 + 1 / 65536, -.125 - 1 / 65536))
        self.assertEqual(exact[480 * 8:481 * 8], struct.pack('<ff', .25, -.25))
        self.assertEqual(exact[-8:], struct.pack('<ff', .375 + 479 / 65536, -.375 - 479 / 65536))
        for mode in ('quantized-early', 'quantized-late'):
            self.assertEqual(probe.expected_pcm(mode), exact)
        gap = probe.expected_pcm('gap')
        self.assertEqual(gap, exact[:480 * 8] + bytes(8) + exact[480 * 8:])
        self.assertEqual(probe.expected_pcm('overlap'), exact[:480 * 8])
        with self.assertRaises(ValueError):
            probe.expected_pcm('unknown')

    def success(self, mode='exact'):
        gap = int(mode == 'gap')
        state = dict(audio_gaps=0, video_gaps=0, output_lost=False, failed=False,
                     encoded=True, muxed=True, video_frames=3, source_audio_frames=1440,
                     playback_source_audio_frames=1440, audio_frames=1440 + gap,
                     timestamp_gap_frames=gap, playback_live_shed_frames=0)
        events = [dict(event='fixture-finish', finished=True)]
        if gap:
            events.insert(0, dict(event='recorder-timestamp-gap', frames=1))
        playback = [dict(sequence=i, silence=False) for i in (1, 2, 3)]
        return state, events, probe.expected_pcm(mode), playback

    def test_success_requires_finish_and_all_source_packets_in_both_consumers(self):
        for mode in ('exact', 'quantized-early', 'quantized-late', 'gap'):
            probe.check_player(mode, *self.success(mode))
        for field, bad in (('source_audio_frames', 1439), ('playback_source_audio_frames', 960),
                           ('audio_frames', 1439), ('encoded', False), ('muxed', False),
                           ('failed', True), ('audio_gaps', 1), ('video_gaps', 1),
                           ('output_lost', True), ('playback_live_shed_frames', 1),
                           ('timestamp_gap_frames', 1), ('video_frames', 0)):
            with self.subTest(field=field):
                state, events, source, playback = self.success()
                state[field] = bad
                with self.assertRaises(AssertionError):
                    probe.check_player('exact', state, events, source, playback)
        state, events, source, playback = self.success()
        bad_inputs = ((state, [], source, playback),
                      (state, [dict(event='fixture-finish', finished=False)], source, playback),
                      (state, events, source[8:], playback),
                      (state, events, source, playback[:2]))
        for args in bad_inputs:
            with self.assertRaises(AssertionError):
                probe.check_player('exact', *args)

    def test_gap_cannot_pass_without_actual_silence_and_report(self):
        state, events, source, playback = self.success('gap')
        with self.assertRaises(AssertionError):
            probe.check_player('gap', state, events, probe.expected_pcm('exact'), playback)
        with self.assertRaises(AssertionError):
            probe.check_player('gap', state, events[1:], source, playback)
        with self.assertRaises(AssertionError):
            probe.check_player('quantized-early', state, events, source, playback)

    def test_overlap_requires_specific_failure_and_preserved_first_packet(self):
        state, _, _, playback = self.success()
        state.update(failed=True, encoded=False, muxed=False, source_audio_frames=480, audio_frames=480)
        events = [dict(event='player-error', reason='recorder-overlapping-audio-reference'),
                  dict(event='fixture-finish', finished=False)]
        source = probe.expected_pcm('overlap')
        probe.check_player('overlap', state, events, source, playback)
        for bad_events in (events[1:], [dict(event='player-error', reason='recorder-audio-copy'), events[1]],
                           [events[0], dict(event='fixture-finish', finished=True)]):
            with self.assertRaises(AssertionError):
                probe.check_player('overlap', state, bad_events, source, playback)
        with self.assertRaises(AssertionError):
            probe.check_player('overlap', state, events, probe.expected_pcm('exact'), playback)

    @patch.object(probe.subprocess, 'check_output')
    def test_mux_checks_decoded_bytes_and_video_count_with_bounded_commands(self, run):
        app = Path('/home/builder/work/alloy/evidence/audio/app')
        video = json.dumps(dict(streams=[dict(nb_read_frames='3')])).encode()
        for mode in ('exact', 'quantized-early', 'quantized-late', 'gap'):
            run.side_effect = [probe.expected_pcm(mode), video]
            result = probe.check_mux(app, mode)
            self.assertEqual(result['decoded_audio_frames'], 1441 if mode == 'gap' else 1440)
        calls = copy.copy(run.call_args_list)
        self.assertTrue(all(call.kwargs['timeout'] == 60 for call in calls))
        self.assertTrue(all(str(app / 'recording.mkv') in call.args[0] for call in calls))
        run.side_effect = [probe.expected_pcm('exact')[:-8]]
        with self.assertRaises(AssertionError):
            probe.check_mux(app, 'exact')
        run.side_effect = [probe.expected_pcm('exact'),
                           json.dumps(dict(streams=[dict(nb_read_frames='2')])).encode()]
        with self.assertRaises(AssertionError):
            probe.check_mux(app, 'exact')


if __name__ == '__main__':
    unittest.main()
