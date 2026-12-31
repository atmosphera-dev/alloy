#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Render CEF then Alloy layers; publish only changed files, preserving mtimes.

Baselines, content-addressed blobs and a crash-resumable publication journal live
outside src. Changed layers are replayed against saved baselines in an isolated
target-only tree, never by resetting the live Chromium checkout. Local edits to
managed files are rejected before publication, including on a no-change rerun.
"""

import argparse
import ast
from collections import Counter
from contextlib import contextmanager
import fcntl
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import sys
import tempfile

import prune_origin
from workspace import temp_path, validate_source, workspace_path

REPO = Path(__file__).resolve().parents[1]
WORK = workspace_path(REPO)
ROOT = WORK / 'src'
STATE = WORK / 'apply-state'


def digest(body):
    return hashlib.sha256(body).hexdigest()


def atomic_json(path, value):
    temp = path.with_suffix('.new')
    temp.write_text(json.dumps(value, indent=2) + '\n')
    os.replace(temp, path)


def relative(name):
    p = PurePosixPath(name)
    if p.is_absolute() or '..' in p.parts or '.git' in p.parts or not p.parts:
        raise RuntimeError(f'Unsafe managed path: {name}')
    return str(p)


def target(root, name):
    p = root / relative(name)
    # Symlinks (including parent directories) may escape the owned tree.
    if p.resolve() != p.absolute():
        raise RuntimeError(f'Symlink in managed path: {p}')
    return p


def patch_files(body, strip):
    names = re.findall(rb'^(?:---|\+\+\+) ([^\t\n]+)', body, re.M)
    return {relative(os.fsdecode(n)[strip:]) for n in names if n != b'/dev/null'}


def run(args, cwd, check=True, env=None, input_data=None):
    p = subprocess.run(list(map(str, args)), cwd=cwd, capture_output=True, input=input_data,
                       env=dict(os.environ, PYTHONDONTWRITEBYTECODE='1',
                                TMPDIR=str(temp_path(WORK)), LC_ALL='C', **(env or {})),
                       timeout=180)
    if check and p.returncode:
        raise RuntimeError(f'{args}:\n{p.stdout.decode(errors="replace")}\n'
                           f'{p.stderr.decode(errors="replace")}')
    return p


@contextmanager
def isolated_git_repository():
    """Select repositories by cwd even when invoked from a Git hook."""
    names = run(['git', 'rev-parse', '--local-env-vars'], WORK).stdout.decode().split()
    inherited = {name: os.environ.pop(name) for name in names if name in os.environ}
    try:
        yield
    finally:
        os.environ.update(inherited)


def capture(path):
    if not path.exists():
        return None
    if not path.is_file():
        raise RuntimeError(f'Expected regular file: {path}')
    body = path.read_bytes()
    sha = digest(body)
    blob = STATE / 'blobs' / sha
    if not blob.exists():
        blob.write_bytes(body)
    return dict(sha256=sha, mode=path.stat().st_mode & 0o777)


def identity(path):
    if not path.exists():
        return None
    return dict(sha256=digest(path.read_bytes()), mode=path.stat().st_mode & 0o777)


def materialize(path, entry):
    if entry is None:
        if path.exists():
            path.unlink()
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    # Replace atomically, with the same filesystem and no partial consumer reads.
    fd, temp = tempfile.mkstemp(prefix='.alloy-', dir=path.parent)
    try:
        with os.fdopen(fd, 'wb') as f:
            f.write((STATE / 'blobs' / entry['sha256']).read_bytes())
            f.flush()
            os.fsync(f.fileno())
        os.chmod(temp, entry['mode'])
        os.replace(temp, path)
    finally:
        if os.path.exists(temp):
            os.unlink(temp)


def publish(state, state_path):
    pending = state['pending']
    touched = 0
    for name in pending.get('remove_dirs', []):
        directory = target(ROOT, name)
        if directory.exists():
            for p in directory.rglob('*'):
                if p.is_file() and str(p.relative_to(ROOT)) not in pending['outputs']:
                    raise RuntimeError(f'Unmanaged file in removed product directory: {p}; preserved')
    for name, desired in pending['outputs'].items():
        p = target(ROOT, name)
        actual = identity(p)
        old = state.get('outputs', {}).get(name, state['baseline'][name])
        if actual not in (old, desired):
            raise RuntimeError(f'Local edit in {name}; preserved, refusing publication')
    for name, desired in pending['outputs'].items():
        p = target(ROOT, name)
        if identity(p) != desired:
            materialize(p, desired)
            touched += 1
    # Remove only the now-empty owned product directories. Untracked files are
    # never silently discarded; they prevent the directory-absence gate.
    for name in pending.get('remove_dirs', []):
        p = target(ROOT, name)
        if p.exists():
            for directory in sorted((d for d in p.rglob('*') if d.is_dir()),
                                    key=lambda d: len(d.parts), reverse=True):
                directory.rmdir()
            p.rmdir()
    state.update(state.pop('pending'))
    atomic_json(state_path, state)
    return touched


def expected_cef_baseline(composition, cef_only=False):
    if composition is None and cef_only:
        return dict(clean=86, offset=21, conflict=10)
    baseline = (composition or {}).get('cef_baseline')
    if (not isinstance(baseline, dict) or set(baseline) != {'clean', 'offset', 'conflict'}
            or any(type(value) is not int or value < 0 for value in baseline.values())):
        raise RuntimeError('patches/series.json must declare valid cef_baseline counts')
    return baseline


def check_replaced_files(overlays, replaced, upstream_has):
    """Refuse files in src/ that no longer sit on the upstream file they replace.

    When upstream moves such a file, ours stays behind at the old path, conflicts
    with nothing, and upstream's own version is built. `replaced_files` in
    series.json names every file that replaces one, so a move cannot pass."""
    if (not isinstance(replaced, list) or not all(isinstance(name, str) for name in replaced)
            or len(set(replaced)) != len(replaced)):
        raise RuntimeError('series.json: replaced_files must be a list of different paths')
    faults = [f'{name}: listed, but not in src/' for name in replaced if name not in overlays]
    for name in overlays:
        if name in replaced and not upstream_has(name):
            faults.append(f'{name}: upstream has no such file any more (moved or removed)')
        elif name not in replaced and upstream_has(name):
            faults.append(f'{name}: replaces an upstream file, but is not listed')
    if faults:
        raise RuntimeError('Files of src/ and upstream do not agree (replaced_files in series.json):\n  '
                           + '\n  '.join(sorted(faults)))


def cef_apply_totals(counts, total_cef, cef_only):
    clean_or_offset = counts.get('clean', 0) + counts.get('offset', 0)
    return dict(applied=clean_or_offset if cef_only else total_cef,
                unresolved=counts.get('conflict', 0) if cef_only else 0)


def parse_cef_patch_config(body):
    """Read the Patcher's literal patch list without executing the checkout."""
    try:
        statement, = ast.parse(body).body
        if not (isinstance(statement, ast.Assign) and len(statement.targets) == 1
                and isinstance(statement.targets[0], ast.Name) and statement.targets[0].id == 'patches'):
            raise ValueError('expected a patches assignment')
        patches = ast.literal_eval(statement.value)
        if not isinstance(patches, list):
            raise ValueError('expected a patch list')
        return patches
    except (SyntaxError, ValueError) as error:
        raise RuntimeError(f'Cannot read CEF patch.cfg: {error}') from error


def load_patch_layers(composition, inputs, paths, repo_roots):
    cfg = ROOT / 'cef/patch/patch.cfg'
    config = cfg.read_bytes()
    inputs['patch.cfg'] = digest(config)
    cef, layers, downstream = [], [], []
    for row in parse_cef_patch_config(config):
        patch = ROOT / 'cef/patch/patches' / (row['name'] + '.patch')
        prefix = relative(row['path']) if row.get('path') else '.'
        cef.append(patch_entry(row['name'], prefix, patch, 0, 'cef', paths, repo_roots,
                               inputs, 'cef/' + row['name'], row.get('condition')))
    if composition is not None:
        for row in composition['series']:
            name = relative(row['patch'])
            prefix = relative(row['root']) if row['root'] != '.' else '.'
            stage = row.get('stage', 'composition')
            if stage not in ('composition', 'after-prune'):
                raise RuntimeError(f'Unknown patch stage: {stage}')
            (layers if stage == 'composition' else downstream).append(
                patch_entry(name, prefix, REPO / 'patches' / name, 1, stage, paths,
                            repo_roots, inputs, name))
    return cef, layers, downstream


def patch_entry(name, prefix, patch, strip, stage, paths, repo_roots, inputs, key, condition=None):
    body = patch.read_bytes()
    files = {relative(str(PurePosixPath(prefix) / path))
             for path in patch_files(body, strip * 2)}
    paths.update(files)
    repo_roots.add(prefix)
    inputs[key] = digest(body)
    return dict(name=name, root=prefix, patch=patch, strip=strip, stage=stage, condition=condition)


def three_way_apply(command, cwd, files):
    """Stage only patch paths in a scratch index; conflicts stay out of the worktree."""
    with tempfile.TemporaryDirectory(prefix='triage-index-', dir=temp_path(WORK)) as tmp:
        env = {'GIT_INDEX_FILE': str(Path(tmp) / 'index')}
        existing = [name for name in files if target(cwd, name).exists()]
        if existing:
            run(['git', '--literal-pathspecs', 'add', '-f', '--', *existing], cwd, env=env)
        result = run([*command, '--3way', '--cached'], cwd, check=False, env=env)
        if result.returncode == 0:
            run(['git', 'checkout-index', '--all', '--force'], cwd, env=env)
            index = run(['git', 'ls-files', '-z'], cwd, env=env).stdout
            staged = {os.fsdecode(name) for name in index.split(b'\0') if name}
            for name in set(existing) - staged:
                target(cwd, name).unlink()
        return result


def patch_failure_files(output, files):
    failed = []
    for name in files:
        if (f'error: patch failed: {name}:' in output or
                f'error: {name}:' in output or f"to '{name}' with conflicts" in output):
            failed.append(name)
    return failed or files


def copy_patch_base_blobs(body, cwd, source_objects):
    """Use the source object store only for reads; Git can freshen packs on writes."""
    base_ids = set(re.findall(rb'^index ([0-9a-f]+)\.\.[0-9a-f]+(?: |$)', body, re.M))
    env = {'GIT_ALTERNATE_OBJECT_DIRECTORIES': source_objects}
    for base in sorted(base_ids):
        if not base.strip(b'0'):
            continue
        result = run(['git', 'cat-file', 'blob', base.decode('ascii')], cwd, check=False, env=env)
        if result.returncode == 0:
            run(['git', 'hash-object', '-w', '--stdin'], cwd, input_data=result.stdout)


def triage_patch(patch_path, cwd, strip=1, source_objects=None):
    """Classify and advance one patch in the scratch tree on success."""
    patch_path = patch_path.resolve()
    options = ['--ignore-whitespace'] if strip == 0 else ['--binary']
    command = ['git', 'apply', f'-p{strip}', '--verbose', *options, patch_path]
    checked = run([*command, '--check'], cwd, check=False)
    output = (checked.stdout + checked.stderr).decode(errors='replace')
    if checked.returncode == 0:
        run(command, cwd)
        status = 'offset' if re.search(r'\(offset [-+]?\d+ lines?\)', output) else 'clean'
        return dict(status=status, failing_files=[], stderr='')

    body = patch_path.read_bytes()
    files = sorted(patch_files(body, strip * 2))
    if strip:
        if source_objects:
            copy_patch_base_blobs(body, cwd, source_objects)
        merged = three_way_apply(command, cwd, files)
        if merged.returncode == 0:
            return dict(status='three_way', failing_files=[], stderr='')
        output += (merged.stdout + merged.stderr).decode(errors='replace')
    return dict(status='conflict', failing_files=patch_failure_files(output, files),
                stderr=output.strip()[-2000:])


def init_triage_mirror(mirror, repo_roots, paths):
    source_objects = {}
    for prefix in sorted(repo_roots):
        directory = mirror / prefix
        directory.mkdir(parents=True, exist_ok=True)
        run(['git', 'init', '--quiet'], directory)
        source_repo = ROOT / prefix
        if source_repo.is_dir():
            source_objects[prefix] = run(
                ['git', 'rev-parse', '--path-format=absolute', '--git-path', 'objects'],
                source_repo).stdout.decode().strip()
    for name in sorted(paths):
        source = target(ROOT, name)
        if source.exists():
            destination = target(mirror, name)
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source, destination)
    return source_objects


def triage_pruning(mirror, paths):
    conflicts = []
    for name in paths:
        path = target(mirror, name)
        before = path.read_bytes() if path.exists() else None
        try:
            after = prune_origin.render(name, before)
        except (RuntimeError, UnicodeError) as error:
            conflicts.append(dict(path=name, error=str(error)))
            continue
        if after != before:
            if after is None:
                path.unlink()
            else:
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(after)
    return conflicts


def cef_condition_unmet(row):
    condition = row['condition']
    return bool(condition) and condition not in os.environ


def triage_rows(rows, mirror, source_objects):
    results = []
    for row in rows:
        if cef_condition_unmet(row):
            result = dict(status='conflict', failing_files=[], condition_unmet=row['condition'],
                          stderr=f"Required environment variable is unset: {row['condition']}")
        else:
            result = triage_patch(row['patch'], mirror / row['root'], row['strip'],
                                  source_objects.get(row['root']))
        results.append(dict(name=row['name'], stage=row['stage'], root=row['root'], **result))
    return results


def run_triage(composition, pin_matches):
    paths = set()
    repo_roots = {'.', 'brave', 'cef'}
    cef, layers, downstream = load_patch_layers(composition, {}, paths, repo_roots)
    prune_paths = prune_origin.discover(ROOT)
    paths.update(prune_paths)
    with tempfile.TemporaryDirectory(prefix='triage-', dir=temp_path(WORK)) as tmp:
        mirror = Path(tmp)
        source_objects = init_triage_mirror(mirror, repo_roots, paths)
        rows = triage_rows([*cef, *layers], mirror, source_objects)
        pruning = triage_pruning(mirror, prune_paths)
        rows.extend(triage_rows(downstream, mirror, source_objects))
    statuses = ('clean', 'offset', 'three_way', 'conflict')
    stage_counts = {}
    for stage in ('cef', 'composition', 'after-prune'):
        counts = Counter(row['status'] for row in rows if row['stage'] == stage)
        stage_counts[stage] = {status: counts[status] for status in statuses}
    totals = {status: sum(counts[status] for counts in stage_counts.values()) for status in statuses}
    return dict(pin_matches=pin_matches, patches=rows, counts=totals,
                stage_counts=stage_counts, prune_conflicts=pruning)


def print_triage(report):
    print(f"{'stage':<15} {'clean':>6} {'offset':>6} {'three_way':>9} {'conflict':>8}")
    for stage, counts in report['stage_counts'].items():
        print(f"{stage:<15} {counts['clean']:>6} {counts['offset']:>6} "
              f"{counts['three_way']:>9} {counts['conflict']:>8}")
    summary = dict(report['counts'], total=len(report['patches']),
                   prune_conflicts=len(report['prune_conflicts']))
    print('ALLOY_APPLY_TRIAGE_SUMMARY', json.dumps(summary, sort_keys=True), flush=True)


def write_triage_report(path, report):
    if path:
        path.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(mode='w', dir=path.parent, delete=False) as temp:
            temporary = Path(temp.name)
            try:
                temp.write(json.dumps(report, indent=2) + '\n')
                temp.close()
                os.replace(temporary, path)
            finally:
                temporary.unlink(missing_ok=True)
    print_triage(report)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', type=Path, required=True)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--cef-only', action='store_true')
    mode.add_argument('--triage', action='store_true', help='report all patches in a scratch mirror')
    parser.add_argument('--report', type=Path)
    args = parser.parse_args()
    try:
        validate_source(WORK, args.root, REPO)
    except RuntimeError as error:
        parser.error(str(error))
    if args.report and args.report.resolve().is_relative_to(ROOT):
        parser.error('Report must be outside src, to preserve no-touch reapplication')
    if args.triage and args.report and (args.report.resolve().is_relative_to(STATE)
                                      or args.report.resolve() == WORK / 'source.lock'):
        parser.error('Triage report must be outside apply-state and cannot replace source.lock')
    with isolated_git_repository():
        apply(args)


def apply(args):
    pins = json.loads((REPO / 'pins.json').read_text())
    with (WORK / 'source.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        pin_matches = {}
        for rel, key in [('.', 'chromium'), ('brave', 'brave-core'), ('cef', 'cef')]:
            got = run(['git', 'rev-parse', 'HEAD'], ROOT / rel).stdout.decode().strip()
            pin_matches[key] = got == pins[key]['revision']
            if not pin_matches[key]:
                if not args.triage:
                    raise RuntimeError(f'{rel} pin mismatch: {got}')
                print(f'WARNING: {key} pin mismatch: {got}', file=sys.stderr, flush=True)
        series_path = REPO / 'patches/series.json'
        series_bytes = series_path.read_bytes() if series_path.exists() else None
        composition = json.loads(series_bytes) if series_bytes is not None else None
        if args.triage:
            if composition is None:
                raise RuntimeError('Full triage requires patches/series.json')
            write_triage_report(args.report, run_triage(composition, pin_matches))
            return
        baseline = expected_cef_baseline(composition, args.cef_only)
        STATE.mkdir(exist_ok=True)
        (STATE / 'blobs').mkdir(exist_ok=True)
        state_path = STATE / 'state.json'
        state = json.loads(state_path.read_text()) if state_path.exists() else dict(schema=1, baseline={})
        if 'pending' in state:
            print('RESUME_PUBLICATION', publish(state, state_path), flush=True)
        if args.cef_only and state.get('mode') == 'full':
            raise RuntimeError('CEF-only measurement would remove composed layers; use the saved report')
        inputs = {'pins': pins}
        paths = set(state['baseline'])
        repo_roots = {'.', 'brave', 'cef'}
        cef, layers, downstream = load_patch_layers(
            None if args.cef_only else composition, inputs, paths, repo_roots)
        if series_bytes is not None:
            inputs['series.json'] = digest(series_bytes)
        prune_paths = []
        if not args.cef_only:
            prune_paths = prune_origin.discover(ROOT)
            paths.update(prune_paths)
            inputs['tools/prune_origin.py'] = digest((REPO / 'tools/prune_origin.py').read_bytes())
        overlays = {}
        if not args.cef_only and (REPO / 'src').exists():
            for p in sorted((REPO / 'src').rglob('*')):
                if p.is_file():
                    name = relative(str(p.relative_to(REPO / 'src')))
                    overlays[name] = p
                    paths.add(name)
                    inputs['src/' + name] = dict(sha256=digest(p.read_bytes()), mode=p.stat().st_mode & 0o777)
        mode = 'cef-only' if args.cef_only else 'full'
        fingerprint = digest(json.dumps(dict(inputs=inputs, mode=mode), sort_keys=True).encode())
        # Refuse external edits even when the patch set has not changed.
        for name, expected in state.get('outputs', {}).items():
            if identity(target(ROOT, name)) != expected:
                raise RuntimeError(f'Local edit in {name}; preserved, refusing replay')
        if state.get('fingerprint') == fingerprint:
            report = dict(state['report'], files_touched=0)
        else:
            for name in sorted(paths):
                if name not in state['baseline']:
                    state['baseline'][name] = capture(target(ROOT, name))
            atomic_json(state_path, state)
            if overlays:
                check_replaced_files(overlays, composition.get('replaced_files'),
                                     lambda name: state['baseline'][name] is not None)
            with tempfile.TemporaryDirectory(prefix='render-', dir=STATE) as tmp:
                mirror = Path(tmp)
                for rel in sorted(repo_roots):
                    d = mirror / rel
                    d.mkdir(parents=True, exist_ok=True)
                    run(['git', 'init', '--quiet'], d)
                for name, entry in state['baseline'].items():
                    if entry is not None:
                        materialize(target(mirror, name), entry)
                rows = []
                for row in cef:
                    if cef_condition_unmet(row):
                        raise RuntimeError(f'Unexpected conditional CEF patch: {row["name"]}')
                    cwd = mirror / row['root']
                    check = run(['git', 'apply', '-p0', '--ignore-whitespace', '--check',
                                 '--verbose', row['patch']], cwd, check=False)
                    actual = run([sys.executable, ROOT / 'cef/tools/patcher.py', '--patch-file',
                                  row['name'], '--patch-dir', cwd], ROOT / 'cef', check=False)
                    status = 'conflict' if actual.returncode else (
                        'offset' if b'offset' in check.stdout + check.stderr else 'clean')
                    if bool(check.returncode) != bool(actual.returncode):
                        raise RuntimeError(f'CEF patcher/check disagree: {row["name"]}')
                    rows.append(dict(name=row['name'], initial=status, final=status,
                                     check=(check.stdout + check.stderr).decode(errors='replace'),
                                     patcher=(actual.stdout + actual.stderr).decode(errors='replace')))
                counts = dict(Counter(r['initial'] for r in rows))
                if any(counts.get(status, 0) != expected for status, expected in baseline.items()):
                    raise RuntimeError(f'Unexpected CEF baseline: {counts}')
                for layer in layers:
                    run(['git', 'apply', '-p1', '--binary', '--check', layer['patch']], mirror / layer['root'])
                    run(['git', 'apply', '-p1', '--binary', layer['patch']], mirror / layer['root'])
                if not args.cef_only:
                    conflicts = {r['name'] for r in rows if r['initial'] == 'conflict'}
                    if conflicts != set(composition.get('cef_resolutions', [])):
                        raise RuntimeError('Composition must cover every conflicted CEF patch')
                    for name, expected in composition['final_files'].items():
                        p = target(mirror, name)
                        got = digest(p.read_bytes()) if p.exists() else None
                        if got != expected:
                            raise RuntimeError(f'Composition differs from exported spike: {name}')
                    for r in rows:
                        r['final'] = 'resolved' if r['initial'] == 'conflict' else 'applied'
                pruning = []
                for name in prune_paths:
                    p = target(mirror, name)
                    before = p.read_bytes() if p.exists() else None
                    after = prune_origin.render(name, before)
                    if after != before:
                        if after is None:
                            p.unlink()
                        else:
                            p.parent.mkdir(parents=True, exist_ok=True)
                            p.write_bytes(after)
                        pruning.append(dict(path=name, action='delete' if after is None else 'rewrite',
                                            before=digest(before) if before is not None else None,
                                            after=digest(after) if after is not None else None))
                        print('PRUNE', pruning[-1]['action'], name, flush=True)
                    if prune_origin.render(name, after) != after:
                        raise RuntimeError(f'Non-idempotent pruning: {name}')
                for layer in downstream:
                    run(['git', 'apply', '-p1', '--binary', '--check', layer['patch']], mirror / layer['root'])
                    run(['git', 'apply', '-p1', '--binary', layer['patch']], mirror / layer['root'])
                for name, p in overlays.items():
                    materialize(target(mirror, name), capture(p))
                outputs = {name: capture(target(mirror, name)) for name in sorted(paths)}
                report = dict(initial_counts=counts, patches=rows, pruning=pruning,
                              **cef_apply_totals(counts, len(rows), args.cef_only))
                remove_dirs = [] if args.cef_only else ['brave/' + d for d in prune_origin.DELETE_DIRS]
                state['pending'] = dict(outputs=outputs, fingerprint=fingerprint, mode=mode,
                                        report=report, remove_dirs=remove_dirs)
                atomic_json(state_path, state)
                report = dict(report, files_touched=publish(state, state_path))
        if args.report:
            args.report.parent.mkdir(parents=True, exist_ok=True)
            atomic_json(args.report, report)
        print(json.dumps({k: v for k, v in report.items() if k not in ('patches', 'pruning')}, sort_keys=True), flush=True)


if __name__ == '__main__':
    main()
