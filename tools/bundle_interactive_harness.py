# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Launch the packaged runner with the cloud harness's synthetic devices."""

import json
import sys

from ark_media_test import require, results_directory, state_directory


class BundleInteractiveRun:
    def __init__(self, bundle, env, hardware, url=None):
        # The VM has no Ark GPU or physical ALSA sink. Substitute device
        # discovery, not protected playback, native input or the runner lifecycle.
        wrapper = ('import json,sys; import ark_media_test as r; '
                   'r.preflight=lambda *a,**k: json.loads(sys.argv[1]); '
                   'raise SystemExit(r.main(sys.argv[2:]))')
        self.env = dict(env, PYTHONPATH=str(bundle / 'support'), PYTHONDONTWRITEBYTECODE='1')
        self.command = [sys.executable, '-c', wrapper, json.dumps(dict(hardware, gpu=None)),
                        '--bundle', str(bundle), '--interactive']
        if url is not None:
            self.command.append(url)
        self.results = results_directory(state_directory(bundle, self.env))
        self.previous = self._result_directories()

    def _result_directories(self):
        return {path for path in self.results.glob('*') if path.is_dir()}

    def result(self):
        new = self._result_directories() - self.previous
        require(len(new) == 1, f'Expected one new interactive result in {self.results}; found {len(new)}.')
        return new.pop()
