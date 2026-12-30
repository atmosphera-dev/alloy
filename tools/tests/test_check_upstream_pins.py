# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later

import copy
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch
from urllib.error import HTTPError

TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))


class CheckUpstreamPinsTest(unittest.TestCase):
    def setUp(self):
        import check_upstream_pins

        self.checker = check_upstream_pins
        self.pins = {
            'brave-core': {'url': 'https://github.com/brave/brave-core.git', 'revision': 'b' * 40,
                           'version': '1.99.52'},
            'chromium': {'tag': '156.0.8078.48', 'revision': 'c' * 40},
            'cef': {'url': 'https://github.com/chromiumembedded/cef.git', 'branch': '8078',
                    'revision': 'a' * 40},
            'tooling': {'node': 'v24.21.0', 'pnpm': '11.28.5', 'brave_depot_tools': 'd' * 40},
        }

    def test_parse_chromium_tag_requires_exact_release_version(self):
        self.assertEqual(self.checker.parse_chromium_tag('158.0.8127.108'),
                         (158, 0, 8127, 108))
        for value in ('v158.0.8127.108', '158.0.8127', '158.0.8127.0108'):
            with self.subTest(value=value), self.assertRaises(ValueError):
                self.checker.parse_chromium_tag(value)

    def test_parse_cef_compatibility_is_data_not_executable_code(self):
        text = ("# comment\n{'chromium_checkout': 'refs/tags/158.0.8127.108', "
                f"'depot_tools_checkout': '{'d' * 40}'" + '}')
        self.assertEqual(self.checker.parse_cef_compatibility(text),
                         ('158.0.8127.108', 'd' * 40))
        with self.assertRaises(ValueError):
            self.checker.parse_cef_compatibility("{'chromium_checkout': str(1)}")

    def test_exact_candidates_are_sorted_with_same_branch_and_even_milestone(self):
        cef = [
            cef_record('160.0.8195.6'),
            cef_record('159.0.8160.7'),
            cef_record('158.0.8127.108'),
            cef_record('156.0.8078.58'),
            cef_record('156.0.8078.48'),
        ]
        brave = [
            brave_record('156.0.8078.58', 'v1.99.55'),
            brave_record('158.0.8127.108', 'v1.100.62'),
            brave_record('158.0.8127.108', 'v1.100.9'),
            brave_record('159.0.8160.7', 'v1.101.2'),
            brave_record('160.0.8195.7', 'v1.102.3'),
        ]
        candidates, unmatched = self.checker.match_upstream_candidates(self.pins, cef, brave)
        self.assertEqual([(row['chromium_tag'], row['kind'], row['brave']['tag'])
                          for row in candidates],
                         [('158.0.8127.108', 'milestone', 'v1.100.62'),
                          ('156.0.8078.58', 'same_branch', 'v1.99.55')])
        self.assertEqual([row['chromium_tag'] for row in unmatched], ['160.0.8195.6'])

    def test_cef_branch_must_agree_with_chromium_tag(self):
        cef = dict(cef_record('158.0.8127.108'), branch='8195')
        with self.assertRaisesRegex(ValueError, 'branch'):
            self.checker.match_upstream_candidates(self.pins, [cef], [])

    def test_candidate_document_preserves_schema_and_requires_tag_parity(self):
        original = copy.deepcopy(self.pins)
        cef = cef_record('158.0.8127.108')
        brave = brave_record('158.0.8127.108', 'v1.100.62')
        candidate = dict(chromium_tag=cef['chromium_tag'], cef=cef, brave=brave)
        tooling = dict(node='v26.13.1', pnpm='11.28.11', brave_depot_tools='d' * 40)
        result = self.checker.build_pins_document(self.pins, candidate, 'c' * 40, tooling)
        self.assertEqual(self.pins, original)
        self.assertEqual(list(result), list(original))
        self.assertEqual(result['brave-core']['version'], '1.100.62')
        self.assertEqual(result['chromium'], dict(tag='158.0.8127.108', revision='c' * 40))
        self.assertEqual(result['cef']['branch'], '8127')
        self.assertEqual(result['tooling'], tooling)
        with self.assertRaisesRegex(ValueError, 'Chromium'):
            self.checker.build_pins_document(self.pins, dict(candidate, chromium_tag='158.0.8127.109'),
                                             'c' * 40, tooling)
        with self.assertRaisesRegex(ValueError, 'revision'):
            self.checker.build_pins_document(self.pins, candidate, 'abc', tooling)

    def test_tooling_proposes_supported_versions_and_keeps_explicit_depot_pin(self):
        brave = dict(brave_record('158.0.8127.108', 'v1.100.62'),
                     tool_requirements=dict(node='>=26.13.1 <27.0.0', pnpm='>=11.28.11'))
        current = dict(node='v24.21.0', pnpm='11.29.0', brave_depot_tools='e' * 40)
        proposed = self.checker.candidate_tooling(current, brave)
        self.assertEqual(proposed, dict(current, node='v26.13.1'))
        brave['depot_tools_revision'] = 'd' * 40
        self.assertEqual(self.checker.candidate_tooling(current, brave)['brave_depot_tools'],
                         'd' * 40)

    def published(self, records, releases):
        """`releases` maps a tag to (name, draft, prerelease); a tag it lacks is not found."""
        def fetch(url):
            tag = url.rsplit('/', 1)[1]
            if tag not in releases:
                raise HTTPError(url, 404, 'not found', None, None)
            name, draft, prerelease = releases[tag]
            return json.dumps(dict(tag_name=tag, name=name, draft=draft, prerelease=prerelease,
                                   published_at='2026-12-02T11:00:00Z'))

        with patch.object(self.checker, 'fetch_text', side_effect=fetch):
            return self.checker.published_brave_records(records, {'160.0.8195.60'})

    def test_a_nightly_or_beta_marked_as_release_is_no_candidate(self):
        nightly, beta, release = (brave_record('160.0.8195.60', tag)
                                  for tag in ('v1.104.32', 'v1.103.58', 'v1.102.73'))
        other = brave_record('160.0.8195.61', 'v1.105.1')
        for unusable in (('Nightly v1.104.32 (Chromium 160.0.8195.60)', False, False),
                         (None, False, False), ('Release v1.104.32', True, False)):
            with self.subTest(unusable=unusable):
                self.assertEqual(self.published([release, beta, nightly, other], {
                    'v1.104.32': unusable,
                    'v1.103.58': ('Beta v1.103.58 (Chromium 160.0.8195.60)', False, False),
                    'v1.102.73': ('Release v1.102.73 (Chromium 160.0.8195.60)', False, False),
                    'v1.105.1': ('Release v1.105.1', False, False),
                }), ([release], []))

    def test_a_prerelease_is_reported_and_no_candidate(self):
        old, new, newest = (brave_record('160.0.8195.60', tag)
                            for tag in ('v1.102.71', 'v1.102.73', 'v1.102.74'))
        name = 'Release v1.102 (Chromium 160.0.8195.60)'
        self.assertEqual(self.published([old, new, newest], {
            'v1.102.73': (name, False, True), 'v1.102.74': (name, False, True)}), ([], [newest]))
        # A final release is still taken; the newer one is only named.
        self.assertEqual(self.published([old, new], {
            'v1.102.71': (name, False, False), 'v1.102.73': (name, False, True)}), ([old], [new]))
        # Nothing older than the final release is of interest.
        self.assertEqual(self.published([old, new], {
            'v1.102.71': (name, False, True), 'v1.102.73': (name, False, False)}), ([new], []))

    def test_report_names_a_release_that_is_not_final_yet(self):
        report = dict(current_chromium='158.0.8127.108', candidates=[], unmatched_cef_heads=[],
                      brave_not_final_yet=[brave_record('160.0.8195.60', 'v1.102.73')],
                      current_tooling_matches=True, tooling_changes={})
        with patch('sys.stdout', new_callable=io.StringIO) as out:
            self.checker.print_report(report, False)
        self.assertIn('Brave v1.102.73 for Chromium 160.0.8195.60: not final yet', out.getvalue())

    def test_brave_metadata_uses_the_commit_and_actual_chromium_tag(self):
        package = dict(config=dict(projects=dict(chrome=dict(tag='158.0.8127.108'))),
                       devEngines=dict(runtime=dict(name='node', version='>=26.13.1 <27.0.0')))
        with patch.object(self.checker, 'fetch_text', return_value=json.dumps(package)) as fetch:
            record = self.checker.read_brave_record('https://github.com/brave/brave-core.git',
                                                    'v1.100.62', 'b' * 40)
        fetch.assert_called_once_with(f'https://raw.githubusercontent.com/brave/brave-core/{"b" * 40}/package.json')
        self.assertEqual(record['chromium_tag'], '158.0.8127.108')
        self.assertEqual(record['tool_requirements'], {'node': '>=26.13.1 <27.0.0'})

    def test_cli_check_and_write_use_exact_chromium_revision(self):
        cef = cef_record('158.0.8127.108')
        brave = brave_record('158.0.8127.108', 'v1.100.62')
        with tempfile.TemporaryDirectory() as tmp:
            pins = Path(tmp) / 'fixture-pins.json'
            pins.write_text(json.dumps(self.pins))
            output = Path(tmp) / 'candidate.json'
            with (patch.object(self.checker, 'discover_cef', return_value=[cef]),
                  patch.object(self.checker, 'discover_brave',
                               return_value=(brave_record('156.0.8078.48', 'v1.99.52'), [brave], [])),
                  patch.object(self.checker, 'resolve_chromium_revision',
                               return_value='c' * 40) as resolve,
                  patch.object(self.checker, 'print_report'),
                  patch('sys.stderr')):
                argv = ['--pins', str(pins), '--json']
                self.assertEqual(self.checker.main(argv + ['--check']), 2)
                self.assertEqual(self.checker.main(argv + ['--target', '158.0.8127.108',
                                                           '--write', str(output)]), 0)
                resolve.assert_called_with('158.0.8127.108')
                self.assertEqual(json.loads(output.read_text())['chromium']['revision'], 'c' * 40)
                self.assertEqual(self.checker.main(argv + ['--target', '158.0.8127.109',
                                                           '--write', str(output)]), 1)
                self.assertEqual(json.loads(output.read_text())['chromium']['tag'], '158.0.8127.108')


def cef_record(tag):
    return dict(chromium_tag=tag, branch=tag.split('.')[2], revision='a' * 40,
                depot_tools_revision='d' * 40)


def brave_record(chromium_tag, tag):
    return dict(chromium_tag=chromium_tag, tag=tag, revision='b' * 40,
                tool_requirements={})
