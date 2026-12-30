#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Find Chromium release tags shared by Brave Core and CEF."""

import argparse
import ast
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import re
import subprocess
import sys
from urllib.error import HTTPError
from urllib.request import urlopen

REPO = Path(__file__).resolve().parents[1]
TIMEOUT = 30
NUMBER = r'(?:0|[1-9][0-9]*)'
TOOL_VERSION = rf'{NUMBER}\.{NUMBER}\.{NUMBER}'
SHA = r'[0-9a-f]{40}'


def full_match(pattern, value):
    return isinstance(value, str) and re.fullmatch(pattern, value) is not None


def parse_chromium_tag(tag):
    if not full_match(rf'{TOOL_VERSION}\.{NUMBER}', tag):
        raise ValueError(f'Invalid Chromium release tag: {tag!r}')
    return tuple(map(int, tag.split('.')))


def require_revision(revision, source):
    if not full_match(SHA, revision):
        raise ValueError(f'Invalid {source} revision: {revision!r}')
    return revision


def parse_cef_compatibility(text):
    try:
        compatibility = ast.literal_eval(text)
        tag = compatibility['chromium_checkout'].removeprefix('refs/tags/')
        revision = compatibility['depot_tools_checkout']
    except (SyntaxError, AttributeError, KeyError, TypeError, ValueError) as error:
        raise ValueError('Invalid CEF CHROMIUM_BUILD_COMPATIBILITY.txt') from error
    parse_chromium_tag(tag)
    return tag, require_revision(revision, 'CEF depot_tools')


def brave_version(tag):
    if not full_match(rf'v{TOOL_VERSION}', tag):
        raise ValueError(f'Invalid Brave release tag: {tag!r}')
    return tuple(map(int, tag[1:].split('.')))


def match_upstream_candidates(current_pins, cef_records, brave_records):
    current = parse_chromium_tag(current_pins['chromium']['tag'])
    brave_by_chromium = {}
    for brave in sorted(brave_records, key=lambda row: brave_version(row['tag'])):
        parse_chromium_tag(brave['chromium_tag'])
        brave_by_chromium[brave['chromium_tag']] = brave

    candidates, unmatched = [], []
    for cef in sorted(cef_records, key=lambda row: parse_chromium_tag(row['chromium_tag']),
                      reverse=True):
        tag = cef['chromium_tag']
        version = parse_chromium_tag(tag)
        if str(version[2]) != cef['branch']:
            raise ValueError(f"CEF branch {cef['branch']} does not match Chromium tag {tag}")
        same_branch = version[:3] == current[:3]
        if version <= current or (not same_branch and (version[0] % 2 or version[2] <= current[2])):
            continue
        if tag in brave_by_chromium:
            candidates.append(dict(chromium_tag=tag, kind='same_branch' if same_branch else 'milestone',
                                   cef=cef, brave=brave_by_chromium[tag]))
        else:
            unmatched.append(cef)
    return candidates, unmatched


def check_tooling_pins(tooling):
    for tool, pattern in (('node', rf'v{TOOL_VERSION}'), ('pnpm', TOOL_VERSION)):
        if not full_match(pattern, tooling[tool]):
            raise ValueError(f'Invalid {tool} pin: {tooling[tool]!r}')
    require_revision(tooling['brave_depot_tools'], 'Brave depot_tools')


def tool_numeric_version(version):
    return tuple(map(int, version.removeprefix('v').split('.')))


def version_for_requirement(current, requirement):
    """Accept the exact versions and comparator ranges used by Brave's devEngines."""
    bounds = []
    for term in requirement.split():
        match = re.fullmatch(rf'([<>]=?|=)?(v?{TOOL_VERSION})', term)
        if not match:
            raise ValueError(f'Unsupported Brave tool requirement: {requirement!r}')
        bounds.append((match[1] or '=', tool_numeric_version(match[2])))
    if not bounds:
        raise ValueError('Empty Brave tool requirement')
    lower = [bound for operator, bound in bounds if operator in ('>=', '=')]
    lower += [(major, minor, patch + 1)
              for operator, (major, minor, patch) in bounds if operator == '>']
    for version in [tool_numeric_version(current), *sorted(lower, reverse=True)]:
        if all(version_satisfies(version, operator, bound) for operator, bound in bounds):
            return ('v' if current.startswith('v') else '') + '.'.join(map(str, version))
    raise ValueError(f'No compatible tool version for {current} under {requirement!r}')


def version_satisfies(version, operator, bound):
    if operator == '=':
        return version == bound
    if operator == '>=':
        return version >= bound
    if operator == '>':
        return version > bound
    if operator == '<=':
        return version <= bound
    return version < bound


def candidate_tooling(current, brave):
    check_tooling_pins(current)
    tooling = dict(current)
    for tool, requirement in brave['tool_requirements'].items():
        tooling[tool] = version_for_requirement(current[tool], requirement)
    if brave.get('depot_tools_revision') is not None:
        tooling['brave_depot_tools'] = brave['depot_tools_revision']
    check_tooling_pins(tooling)
    return tooling


def build_pins_document(current_pins, candidate, chromium_revision, tooling):
    chromium_tag = candidate['chromium_tag']
    cef, brave = candidate['cef'], candidate['brave']
    version = parse_chromium_tag(chromium_tag)
    if (chromium_tag != cef['chromium_tag'] or chromium_tag != brave['chromium_tag']
            or str(version[2]) != cef['branch']):
        raise ValueError('CEF and Brave must select the exact same Chromium release tag')
    brave_version(brave['tag'])
    check_tooling_pins(tooling)
    return dict(current_pins, **{
        'brave-core': dict(current_pins['brave-core'], version=brave['tag'][1:],
                           revision=require_revision(brave['revision'], 'Brave')),
        'chromium': dict(current_pins['chromium'], tag=chromium_tag,
                         revision=require_revision(chromium_revision, 'Chromium')),
        'cef': dict(current_pins['cef'], branch=cef['branch'],
                    revision=require_revision(cef['revision'], 'CEF')),
        'tooling': dict(current_pins['tooling'], **tooling),
    })


def remote_refs(url, options, pattern):
    result = subprocess.run(['git', 'ls-remote', *options, url, pattern], check=True,
                            capture_output=True, text=True, timeout=TIMEOUT)
    return {ref: require_revision(revision, ref)
            for revision, ref in (line.split('\t') for line in result.stdout.splitlines())}


def fetch_text(url):
    with urlopen(url, timeout=TIMEOUT) as response:
        return response.read().decode('utf-8')


def github_raw_url(repo_url, revision, path):
    match = re.fullmatch(r'https://github\.com/([\w.-]+/[\w.-]+?)(?:\.git)?/?', repo_url)
    if not match:
        raise ValueError(f'Expected a public GitHub repository URL: {repo_url!r}')
    return f'https://raw.githubusercontent.com/{match[1]}/{revision}/{path}'


def read_cef_record(url, branch, revision):
    tag, depot_tools = parse_cef_compatibility(fetch_text(
        github_raw_url(url, revision, 'CHROMIUM_BUILD_COMPATIBILITY.txt')))
    return dict(branch=branch, revision=revision, chromium_tag=tag, depot_tools_revision=depot_tools)


def discover_cef(pins, branches):
    url = pins['cef']['url']
    current_branch = parse_chromium_tag(pins['chromium']['tag'])[2]
    heads = remote_refs(url, ['--heads'], 'refs/heads/[0-9]*')
    revisions = {ref.removeprefix('refs/heads/'): revision for ref, revision in heads.items()
                 if full_match(r'refs/heads/[0-9]+', ref)}
    selected = branches or [branch for branch in revisions if int(branch) >= current_branch]
    if not selected:
        raise ValueError('No CEF branches found at or above the current pin')
    records = []
    for branch in selected:
        if branch not in revisions:
            raise ValueError(f'No CEF branch {branch}')
        records.append(read_cef_record(url, branch, revisions[branch]))
    return records


def parse_brave_package(package, tag, revision):
    projects = package['config']['projects']
    chromium_tag = projects['chrome']['tag']
    parse_chromium_tag(chromium_tag)
    engines = package.get('devEngines', {})
    requirements = {}
    for key, tool in (('runtime', 'node'), ('packageManager', 'pnpm')):
        if key in engines:
            if engines[key]['name'] != tool:
                raise ValueError(f'Unexpected Brave devEngines.{key} in {tag}')
            requirements[tool] = engines[key]['version']
    return dict(tag=tag, revision=revision, chromium_tag=chromium_tag,
                tool_requirements=requirements,
                depot_tools_revision=projects.get('depot_tools', {}).get('revision'))


def read_brave_record(url, tag, revision):
    package = json.loads(fetch_text(github_raw_url(url, revision, 'package.json')))
    return parse_brave_package(package, tag, revision)


def brave_release_state(tag):
    """'final', 'not final yet' or None: Brave marks a nightly as a normal release at
    times, so only its own word for users, a name that begins with "Release", counts."""
    url = f'https://api.github.com/repos/brave/brave-browser/releases/tags/{tag}'
    try:
        release = json.loads(fetch_text(url))
    except HTTPError as error:
        if error.code == 404:
            return None
        raise
    if (release['tag_name'] != tag or release['draft'] or not release['published_at']
            or not (release['name'] or '').startswith('Release')):
        return None
    return 'not final yet' if release['prerelease'] else 'final'


def published_brave_records(records, chromium_tags):
    """The newest final release for each Chromium tag, and newer ones that are not final yet.

    Core's numbered tags also include builds that Brave never promoted to a release."""
    remaining = set(chromium_tags)
    final, not_final = [], {}
    for record in sorted(records, key=lambda row: brave_version(row['tag']), reverse=True):
        tag = record['chromium_tag']
        if tag not in remaining:
            continue
        state = brave_release_state(record['tag'])
        if state == 'final':
            remaining.remove(tag)
            final.append(record)
        elif state:
            not_final.setdefault(tag, record)
    return final, list(not_final.values())


def discover_brave(pins, chromium_tags):
    url = pins['brave-core']['url']
    current_tag = 'v' + pins['brave-core']['version']
    current_version = brave_version(current_tag)
    pinned = read_brave_record(url, current_tag, pins['brave-core']['revision'])
    if not chromium_tags:
        return pinned, [], []
    refs = remote_refs(url, ['--tags'], 'refs/tags/v*')
    releases = [(ref.removeprefix('refs/tags/'), refs.get(ref + '^{}', revision))
                for ref, revision in refs.items() if full_match(rf'refs/tags/v{TOOL_VERSION}', ref)]
    upcoming = [(tag, revision) for tag, revision in releases if brave_version(tag) > current_version]

    def read_release(release):
        return read_brave_record(url, *release)

    with ThreadPoolExecutor(max_workers=12) as pool:
        upcoming_records = list(pool.map(read_release, upcoming))
    return pinned, *published_brave_records(upcoming_records, chromium_tags)


def resolve_chromium_revision(tag):
    parse_chromium_tag(tag)
    text = fetch_text(f'https://chromium.googlesource.com/chromium/src/+/refs/tags/{tag}?format=JSON')
    return require_revision(json.loads(text.removeprefix(")]}'\n"))['commit'], 'Chromium')


def parse_branches(value):
    branches = value.split(',')
    if any(not full_match(NUMBER, branch) for branch in branches):
        raise argparse.ArgumentTypeError('expected comma-separated CEF branch numbers')
    return list(dict.fromkeys(branches))


def print_report(report, as_json):
    if as_json:
        print(json.dumps(report, indent=2))
        return
    print(f"Current Chromium: {report['current_chromium']}")
    for candidate in report['candidates']:
        print(f"{candidate['chromium_tag']}  {candidate['kind']}  "
              f"Brave {candidate['brave']['tag']}  CEF {candidate['cef']['branch']}")
    for cef in report['unmatched_cef_heads']:
        print(f"Unmatched CEF {cef['branch']}: Chromium {cef['chromium_tag']}")
    for brave in report['brave_not_final_yet']:
        print(f"Brave {brave['tag']} for Chromium {brave['chromium_tag']}: not final yet")
    if not report['candidates']:
        print('No newer exact match.')
    if not report['current_tooling_matches']:
        print('Current tooling pins do not meet the pinned Brave requirements.')
    for tool, values in report['tooling_changes'].items():
        print(f"{tool}: {values['current']} -> {values['candidate']}")
    if report.get('written'):
        print(f"Wrote {ascii(report['written'])[1:-1]}")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--pins', type=Path, default=REPO / 'pins.json')
    parser.add_argument('--branches', type=parse_branches)
    parser.add_argument('--target')
    parser.add_argument('--json', action='store_true')
    parser.add_argument('--check', action='store_true')
    parser.add_argument('--write', type=Path)
    args = parser.parse_args(argv)
    try:
        pins = json.loads(args.pins.read_text())
        current = pins['chromium']['tag']
        current_version = parse_chromium_tag(current)
        if args.target:
            parse_chromium_tag(args.target)
        cef = discover_cef(pins, args.branches)
        chromium_tags = {row['chromium_tag'] for row in cef
                         if parse_chromium_tag(row['chromium_tag']) > current_version}
        pinned_brave, brave, not_final = discover_brave(pins, chromium_tags)
        if pinned_brave['chromium_tag'] != current:
            raise ValueError('Pinned Brave does not select the pinned Chromium tag')
        current_tooling = pins['tooling']
        expected_current = candidate_tooling(current_tooling, pinned_brave)
        candidates, unmatched = match_upstream_candidates(pins, cef, brave)
        for row in candidates:
            row['chromium_revision'] = resolve_chromium_revision(row['chromium_tag'])
        selected = next((row for row in candidates if not args.target or
                         row['chromium_tag'] == args.target), None)
        if selected is None and (args.target or args.write):
            raise ValueError(f'No newer exact match for {args.target or "a candidate pins document"}')
        report = dict(current_chromium=current, candidates=candidates, unmatched_cef_heads=unmatched,
                      brave_not_final_yet=not_final,
                      current_tooling_matches=expected_current == current_tooling,
                      tooling_changes={})
        if selected:
            tooling = candidate_tooling(current_tooling, selected['brave'])
            document = build_pins_document(pins, selected, selected['chromium_revision'], tooling)
            report['candidate_pins'] = document
            report['tooling_changes'] = {tool: dict(current=current_tooling[tool], candidate=value)
                                         for tool, value in tooling.items()
                                         if value != current_tooling[tool]}
            if args.write:
                args.write.write_text(json.dumps(document, indent=2) + '\n', encoding='ascii')
                report['written'] = str(args.write)
        print_report(report, args.json)
        return 2 if args.check and candidates else 0
    except (KeyError, TypeError, ValueError, OSError, subprocess.SubprocessError) as error:
        details = getattr(error, 'stderr', None) or str(error)
        print(f'Upstream pin check failed: {ascii(details.strip())[1:-1]}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
