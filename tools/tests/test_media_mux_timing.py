# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from fractions import Fraction
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from guest_test_support.media import mux_timing


class MuxTiming(unittest.TestCase):
    def setUp(self):
        self.ids = [None, 17, 17, 19]
        self.supplied = [dict(index=i, ready_app_us=10500 + pts, reference_us=10500 + pts + i * 16667,
                              pts_us=pts, numbered=number is not None,
                              number=number or 0)
                         for i, (number, pts) in enumerate(zip(self.ids, (0, 16500, 32800, 50000)))]
        self.timing = dict(streams=[dict(time_base='1/2000')], frames=[dict(pts=x) for x in (2, 36, 68, 102)])

    def test_declared_bases_half_away_and_independent_offset(self):
        self.assertEqual(mux_timing.rescale(-500, Fraction(1, 1000000), Fraction(1, 1000)), -1)
        self.assertEqual(mux_timing.check_frames(self.ids, self.supplied, self.timing, '1/1000', 10500, 10000), 1000)

    def test_file_time_is_the_nearest_millisecond_and_advances(self):
        times, previous = [], None
        for pts in (0, 16499, 33500, 69786, 70445, 87575):
            previous = mux_timing.file_time_us(pts, previous)
            times.append(previous)
        self.assertEqual(times, [0, 16000, 34000, 70000, 71000, 88000])

    def test_pictures_within_one_millisecond_need_their_own_ticks(self):
        supplied = [dict(index=index, ready_app_us=10000 + pts, pts_us=pts, numbered=False, number=0)
                    for index, pts in enumerate((0, 69786, 70445))]
        def check(ticks):
            timing = dict(streams=[dict(time_base='1/1000')], frames=[dict(pts=tick) for tick in ticks])
            return mux_timing.check_frames([None] * 3, supplied, timing, '1/1000', 10000, 10000)
        self.assertEqual(check((0, 70, 71)), 555)
        with self.assertRaisesRegex(ValueError, 'PTS 70 != 71'):
            check((0, 70, 70))

    def test_wrong_tick_preserves_order_and_can_pass_old_error_band(self):
        self.timing['frames'][3]['pts'] -= 1
        with self.assertRaisesRegex(ValueError, 'PTS'):
            mux_timing.check_frames(self.ids, self.supplied, self.timing, '1/1000', 10500, 10000)

    def test_wrong_id_with_perfect_pts_fails(self):
        self.ids[2] = 18
        with self.assertRaisesRegex(ValueError, 'identity/order'):
            mux_timing.check_frames(self.ids, self.supplied, self.timing, '1/1000', 10500, 10000)

    def test_dropped_unnumbered_frame_fails(self):
        with self.assertRaisesRegex(ValueError, 'count'):
            mux_timing.check_frames(self.ids[1:], self.supplied, self.timing, '1/1000', 10500, 10000)

    def test_marker_keeps_zero_and_unnumbered_distinct(self):
        encoded_zero = bytes([255 if 0xa5000000 & (1 << i) else 0 for i in range(32)]) + bytes(224)
        self.assertEqual(mux_timing.marker_id(encoded_zero), 0)
        self.assertIsNone(mux_timing.marker_id(bytes(256)))
        with self.assertRaisesRegex(ValueError, 'Incomplete'):
            mux_timing.marker_id(bytes(255))

    @unittest.skipUnless(shutil.which('ffmpeg') and shutil.which('ffprobe'), 'FFmpeg not installed')
    def test_reference_encoder_and_mux_round_separately(self):
        with tempfile.TemporaryDirectory(prefix='mux-ticks-') as directory:
            root = Path(directory)
            source = root / 'video.mkv'
            recording = root / 'recording.mkv'
            audio = root / 'audio.f32'
            audio.write_bytes(bytes(4800 * 2 * 4))
            ffmpeg = ['ffmpeg', '-v', 'error', '-nostdin', '-n']
            subprocess.run(ffmpeg + ['-f', 'lavfi', '-i', 'color=c=black:s=32x32:r=60',
                '-vf', 'settb=1/1000000,setpts=if(eq(N\\,0)\\,0\\,if(eq(N\\,1)\\,16500\\,32800))',
                '-frames:v', '3', '-an', '-c:v', 'libx264', '-preset', 'ultrafast', '-crf', '0',
                '-pix_fmt', 'yuv420p', '-fps_mode', 'passthrough', '-enc_time_base', '1:1000000',
                '-g', '60', '-threads', '8', str(source)], check=True, timeout=30)
            subprocess.run(ffmpeg + ['-copyts', '-itsoffset', '0.000500', '-i', str(source),
                '-itsoffset', '0.000000', '-f', 'f32le', '-ar', '48000', '-ac', '2', '-i', str(audio),
                '-map', '0:v', '-map', '1:a', '-c', 'copy', str(recording)], check=True, timeout=30)
            probe = ['ffprobe', '-v', 'error', '-select_streams', 'v:0', '-of', 'json']
            encoder = json.loads(subprocess.check_output(probe + ['-show_entries', 'stream=time_base', str(source)],
                                                         timeout=30))
            timing = json.loads(subprocess.check_output(probe + ['-show_frames', '-show_entries',
                'stream=time_base:frame=pts', str(recording)], timeout=30))
            supplied = [dict(row, numbered=False) for row in self.supplied[:3]]
            self.assertEqual(mux_timing.check_frames([None] * 3, supplied, timing,
                encoder['streams'][0]['time_base'], 10500, 10000), 1000)
