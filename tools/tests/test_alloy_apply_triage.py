# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later

from contextlib import redirect_stderr, redirect_stdout
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import alloy_apply


def git(directory, *args):
    names = subprocess.check_output(['git', 'rev-parse', '--local-env-vars'], text=True).split()
    env = {name: value for name, value in os.environ.items() if name not in names}
    return subprocess.check_output(['git', '-C', str(directory), *args], env=env)


def init_repo(directory):
    directory.mkdir(parents=True, exist_ok=True)
    git(directory, 'init', '-q')
    git(directory, 'config', 'user.name', 'Alloy test')
    git(directory, 'config', 'user.email', 'test@example.invalid')
    git(directory, 'config', 'commit.gpgSign', 'false')
    git(directory, 'commit', '-qm', 'empty', '--allow-empty')
    return git(directory, 'rev-parse', 'HEAD').decode().strip()


def snapshot(directory):
    return {str(path.relative_to(directory)): (path.stat().st_mode, path.stat().st_mtime_ns,
                                               path.read_bytes() if path.is_file() else None)
            for path in [directory, *directory.rglob('*')]}


class ApplyTriageTest(unittest.TestCase):
    def test_expected_baseline_is_required_except_for_standalone_cef(self):
        baseline = dict(clean=2, offset=1, conflict=0)
        self.assertEqual(alloy_apply.expected_cef_baseline(dict(cef_baseline=baseline)), baseline)
        for invalid in ({}, dict(cef_baseline=dict(clean=True, offset=1, conflict=0))):
            with self.subTest(invalid=invalid), self.assertRaisesRegex(RuntimeError, 'cef_baseline'):
                alloy_apply.expected_cef_baseline(invalid)
        self.assertEqual(alloy_apply.expected_cef_baseline(None, cef_only=True),
                         dict(clean=86, offset=21, conflict=10))

    def test_apply_counts_are_derived_from_the_input(self):
        counts = dict(clean=2, offset=3, conflict=4)
        self.assertEqual(alloy_apply.cef_apply_totals(counts, 9, cef_only=True),
                         dict(applied=5, unresolved=4))
        self.assertEqual(alloy_apply.cef_apply_totals(counts, 9, cef_only=False),
                         dict(applied=9, unresolved=0))

    def test_a_replaced_file_must_still_exist_upstream(self):
        upstream = {'a/kept.cc', 'new/moved.cc'}
        check = lambda overlays, replaced: alloy_apply.check_replaced_files(
            dict.fromkeys(overlays), replaced, upstream.__contains__)
        check(['a/kept.cc', 'alloy/own.cc'], ['a/kept.cc'])
        for overlays, replaced, fault in (
                (['old/moved.cc'], ['old/moved.cc'], 'old/moved.cc: upstream has no such file'),
                (['a/kept.cc'], [], 'a/kept.cc: replaces an upstream file, but is not listed'),
                ([], ['a/kept.cc'], 'a/kept.cc: listed, but not in src/'),
                ([], ['a/kept.cc', 'a/kept.cc'], 'list of different paths'),
                ([], None, 'list of different paths')):
            with self.subTest(fault=fault), self.assertRaisesRegex(RuntimeError, fault):
                check(overlays, replaced)

    def test_every_replaced_file_is_in_the_repository(self):
        root = Path(alloy_apply.__file__).resolve().parents[1]
        replaced = json.loads((root / 'patches/series.json').read_text())['replaced_files']
        overlays = [str(path.relative_to(root / 'src')) for path in (root / 'src').rglob('*')
                    if path.is_file()]
        alloy_apply.check_replaced_files(dict.fromkeys(overlays), replaced, replaced.__contains__)

    def test_patch_config_is_read_as_data(self):
        self.assertEqual(alloy_apply.parse_cef_patch_config(b"# comment\npatches = [{'name': 'one'}]"),
                         [{'name': 'one'}])
        with self.assertRaisesRegex(RuntimeError, 'patch.cfg'):
            alloy_apply.parse_cef_patch_config(b'patches = list()')

    def test_git_fixture_ignores_callers_repository_selection(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            root = directory / 'repo'
            with patch.dict(os.environ, {'GIT_DIR': str(directory / 'foreign/.git'),
                                         'GIT_WORK_TREE': str(directory / 'foreign')}):
                init_repo(root)
            self.assertTrue((root / '.git').is_dir())
            self.assertFalse((directory / 'foreign').exists())

    def test_triage_patch_reports_clean_offset_three_way_and_conflict(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / 'mirror'
            init_repo(root)
            file = root / 'file.txt'
            original = ''.join(f'line {i}\n' for i in range(12))
            changed = original.replace('line 5\n', 'proposed\n')
            file.write_text(original)
            git(root, 'add', 'file.txt')
            git(root, 'commit', '-qm', 'original')
            file.write_text(changed)
            patch_file = Path(tmp) / 'change.patch'
            patch_file.write_bytes(git(root, 'diff', '--full-index'))

            cases = [
                ('clean', original, changed),
                ('offset', 'prefix\n' + original, 'prefix\n' + changed),
                ('three_way', original.replace('line 3\n', 'local\n'),
                 changed.replace('line 3\n', 'local\n')),
                ('conflict', original.replace('line 5\n', 'local\n'), None),
            ]
            for expected, before, after in cases:
                with self.subTest(status=expected):
                    file.write_text(before)
                    result = alloy_apply.triage_patch(patch_file, root)
                    self.assertEqual(result['status'], expected)
                    self.assertEqual(result['failing_files'], ['file.txt'] if after is None else [])
                    self.assertEqual(file.read_text(), after if after is not None else before)
            self.assertIn('file.txt', result['stderr'])

    def test_real_git_pack_stays_untouched_during_three_way_triage(self):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            root, repo = work / 'src', work / 'repo'
            init_repo(root)
            (root / 'cef/patch').mkdir(parents=True)
            (root / 'cef/patch/patch.cfg').write_text('patches = []\n')
            (repo / 'patches').mkdir(parents=True)
            file = root / 'shared.txt'
            original = ''.join(f'line {i}\n' for i in range(12))
            file.write_text(original)
            git(root, 'add', 'shared.txt')
            git(root, 'commit', '-qm', 'base')
            file.write_text(original.replace('line 5\n', 'incoming\n'))
            (repo / 'patches/composition.patch').write_bytes(git(root, 'diff', '--full-index'))
            file.write_text(original.replace('line 3\n', 'local\n'))
            git(root, 'commit', '-qam', 'local')
            git(root, 'gc', '--quiet', '--prune=now')
            packs = list((root / '.git/objects/pack').glob('*.pack'))
            self.assertTrue(packs)
            for pack in packs:
                os.utime(pack, (1, 1))
            before = snapshot(root)
            composition = dict(series=[dict(patch='composition.patch', root='.')])
            with (patch.multiple(alloy_apply, REPO=repo, WORK=work, ROOT=root),
                  patch.object(alloy_apply, 'temp_path', return_value=work),
                  patch.object(alloy_apply.prune_origin, 'discover', return_value=[])):
                report = alloy_apply.run_triage(composition, {})
            self.assertEqual(report['patches'][0]['status'], 'three_way')
            self.assertEqual(snapshot(root), before)

    def test_cli_triages_every_layer_without_touching_checkout_or_apply_state(self):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            root, repo, state = (work / path for path in ('src', 'repo', 'apply-state'))
            chromium = init_repo(root)
            brave = init_repo(root / 'brave')
            init_repo(root / 'cef')
            pins = {'chromium': {'revision': chromium}, 'brave-core': {'revision': brave},
                    'cef': {'revision': '0' * 40}}
            (repo / 'patches').mkdir(parents=True)
            (repo / 'pins.json').write_text(json.dumps(pins))
            (root / 'cef/patch/patches').mkdir(parents=True)
            (root / 'cef/patch/patch.cfg').write_text(
                "patches = [{'name': 'conditional', 'condition': 'ALLOY_TEST_DISABLED_CEF_PATCH'}, "
                "{'name': 'cef-first'}]\n")
            (root / 'cef/patch/patches/conditional.patch').write_text(
                '--- shared.txt\n+++ shared.txt\n@@ -1 +1 @@\n-start\n+disabled\n')
            (root / 'shared.txt').write_text('start\n')
            (root / 'cef/patch/patches/cef-first.patch').write_text(
                '--- shared.txt\n+++ shared.txt\n@@ -1 +1 @@\n-start\n+cef\n')
            layers = [('compose.patch', 'composition', 'cef', 'compose'),
                      ('broken.patch', 'after-prune', 'wrong', 'broken'),
                      ('last.patch', 'after-prune', 'pruned', 'end')]
            series = []
            for name, stage, old, new in layers:
                series.append(dict(patch=name, root='.', stage=stage))
                (repo / 'patches' / name).write_text(
                    f'--- a/shared.txt\n+++ b/shared.txt\n@@ -1 +1 @@\n-{old}\n+{new}\n')
            (repo / 'patches/series.json').write_text(json.dumps(dict(series=series)))
            state.mkdir()
            (state / 'state.json').write_text('{"pending": {"must_not_resume": true}}\n')
            before = snapshot(root), snapshot(state)
            report = work / 'triage.json'
            argv = ['alloy_apply.py', '--root', str(root), '--triage', '--report', str(report)]
            stdout = io.StringIO()
            def prune(name, body):
                return body.replace(b'compose', b'pruned') if body else body

            with (patch.multiple(alloy_apply, REPO=repo, WORK=work, ROOT=root, STATE=state),
                  patch.object(alloy_apply, 'temp_path', return_value=work),
                  patch.object(alloy_apply, 'validate_source'),
                  patch.object(alloy_apply.prune_origin, 'discover', return_value=['shared.txt']),
                  patch.object(alloy_apply.prune_origin, 'render', side_effect=prune),
                  patch.object(sys, 'argv', argv), redirect_stdout(stdout), redirect_stderr(io.StringIO())):
                with patch.dict(os.environ, {'GIT_DIR': str(work / 'unrelated/.git'),
                                             'GIT_WORK_TREE': str(work / 'unrelated')}):
                    alloy_apply.main()
                    self.assertEqual(os.environ['GIT_DIR'], str(work / 'unrelated/.git'))
                argv[-1] = str(state / 'state.json')
                with self.assertRaises(SystemExit):
                    alloy_apply.main()

            result = json.loads(report.read_text())
            self.assertEqual(result['pin_matches'], {'chromium': True, 'brave-core': True, 'cef': False})
            self.assertEqual([(row['name'], row['stage'], row['status']) for row in result['patches']],
                             [('conditional', 'cef', 'conflict'), ('cef-first', 'cef', 'clean'),
                              ('compose.patch', 'composition', 'clean'),
                              ('broken.patch', 'after-prune', 'conflict'),
                              ('last.patch', 'after-prune', 'clean')])
            self.assertIn('ALLOY_TEST_DISABLED_CEF_PATCH', result['patches'][0]['stderr'])
            self.assertFalse((work / 'unrelated').exists())
            self.assertIn('ALLOY_APPLY_TRIAGE_SUMMARY', stdout.getvalue())
            self.assertEqual((snapshot(root), snapshot(state)), before)
