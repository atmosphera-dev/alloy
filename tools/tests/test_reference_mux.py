# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Run inside the project build guest: exercise the app's actual mux command."""
from array import array
import json
from pathlib import Path
import subprocess
import tempfile
import unittest


class ReferenceMuxTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        cls.build = Path(cls.temp.name)
        source = cls.build / 'mux.cc'
        source.write_text('''#include "brave/alloy/guest/media/reference_mux.h"
#include <iostream>
int main(int argc, char** argv) {
  if (argc != 4) return 2;
  for (const auto& arg : alloy::reference::RecordingMuxArguments(argv[1],
      std::stoull(argv[2]), std::stoull(argv[3]))) std::cout << arg << '\\0';
}
''')
        cls.driver = cls.build / 'mux'
        subprocess.run(['g++', '-std=c++20', '-Wall', '-Wextra', '-Werror',
            '-I' + str(Path(__file__).resolve().parents[2] / 'src'), str(source),
            '-o', str(cls.driver)], check=True, capture_output=True)

    def test_both_track_origins_and_all_samples_survive_the_actual_mux(self):
        for video_base, audio_base in ((227370, 293672), (293672, 227370),
                                       (123456789, 123456789), (9999999, 11234566)):
            with self.subTest(video_base=video_base, audio_base=audio_base):
                root = self.build / f'{video_base}-{audio_base}'
                root.mkdir()
                subprocess.run(['ffmpeg', '-v', 'error', '-nostdin', '-f', 'lavfi',
                    '-i', 'color=size=16x16:rate=10:duration=1', '-c:v', 'ffv1',
                    str(root / 'video.mkv')], check=True, capture_output=True)
                pcm = array('f', ((i % 127 - 63) / 128 for i in range(48000 * 2))).tobytes()
                (root / 'audio.f32').write_bytes(pcm)
                args = subprocess.check_output([str(self.driver), str(root), str(video_base),
                                                str(audio_base)]).decode().split('\0')[:-1]
                subprocess.run(args, check=True, capture_output=True)
                output = str(root / 'recording.mkv')
                streams = json.loads(subprocess.check_output(['ffprobe', '-v', 'error',
                    '-show_entries', 'stream=codec_type,start_time', '-of', 'json', output]))['streams']
                starts = {s['codec_type']: float(s['start_time']) * 1000000 for s in streams}
                origin = min(video_base, audio_base)
                self.assertAlmostEqual(starts['video'], video_base - origin, delta=501)
                self.assertAlmostEqual(starts['audio'], audio_base - origin, delta=501)
                decoded = subprocess.check_output(['ffmpeg', '-v', 'error', '-nostdin', '-i', output,
                    '-map', '0:a:0', '-c:a', 'pcm_f32le', '-f', 'f32le', 'pipe:1'])
                self.assertEqual(decoded, pcm)
                frames = json.loads(subprocess.check_output(['ffprobe', '-v', 'error',
                    '-select_streams', 'v:0', '-show_entries', 'frame=best_effort_timestamp_time',
                    '-of', 'json', output]))['frames']
                self.assertEqual(len(frames), 10)
                for index, frame in enumerate(frames):
                    self.assertAlmostEqual(float(frame['best_effort_timestamp_time']) * 1000000,
                        video_base - origin + index * 100000, delta=501)


if __name__ == '__main__':
    unittest.main()
