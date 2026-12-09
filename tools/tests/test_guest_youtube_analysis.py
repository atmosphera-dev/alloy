# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from pathlib import Path
import sys
import unittest
from unittest.mock import Mock, patch
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from guest_test_support.media import youtube


class YouTubeAnalysisTests(unittest.TestCase):
    def test_source_mode_is_current_not_optimal(self):
        value = youtube.stats('Current / Optimal Res 854x480@30 / 1920x1080@60\n0 dropped of 1200')
        self.assertEqual(value['selected_mode'], (854, 480, 30))
        self.assertEqual(value['source_total'], 1200)
        self.assertNotEqual(value['selected_mode'], (1920, 1080, 60))

    def test_visible_refusal_is_reported_even_without_navigation_completion(self):
        client = Mock()
        client.events = []
        client.command.return_value = dict(ok=True, request=1)
        client.wait.side_effect = self.wait_with_unfinished_navigation
        with patch.object(youtube, 'snapshot', return_value=(Path('initial.png'), "You're not a bot")):
            result = youtube.run(client, Path('.'), 'https://www.youtube.com/watch?v=test', 10)
        self.assertFalse(result['available'])
        self.assertEqual(result['reason'], 'site-refused-playback')

    def test_non_refusal_does_not_progress_to_input_without_navigation_completion(self):
        client = Mock()
        client.events = []
        client.command.return_value = dict(ok=True, request=1)
        client.wait.side_effect = self.wait_with_unfinished_navigation
        with patch.object(youtube, 'snapshot', return_value=(Path('initial.png'), 'Video player')) as snap:
            with self.assertRaisesRegex(AssertionError, 'navigation not complete'):
                youtube.run(client, Path('.'), 'https://www.youtube.com/watch?v=test', 10)
        snap.assert_called_once()
        self.assertFalse(any(call.args[0].startswith('click ') for call in client.command.call_args_list))

    @staticmethod
    def wait_with_unfinished_navigation(kind, *_, **__):
        if kind == 'load':
            raise AssertionError('navigation not complete')
        if kind == 'frame':
            return dict(document=1)


if __name__ == '__main__':
    unittest.main()
