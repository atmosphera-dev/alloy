#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Collect and assemble the ten design-2 guest acceptance rows."""
import argparse
import ctypes
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shlex
import shutil
import stat
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
from ark_media_test import verify_bundle
from guest_stream_probe import GPU_STREAM_CHECKS, STREAM_PASS
from guest_test_support.sdk_compile import check_program, compile_consumer
from package_sdk_linux import EXCLUDED_CEF_HEADERS, EXCLUDED_CEF_SYMBOLS, SDK_API_HASH, stage_sdk_headers
from workspace import runtime_lock, temp_path, validate_output, workspace_path

TOOLS = Path(__file__).resolve().parent
REPO = TOOLS.parent
WORK = workspace_path(REPO)

CPU_COMPLETE = 'CPU_COMPLETE_HARDWARE_PENDING'
PACKAGE_PASS = 'GUEST_PACKAGE_PASS'
ARK_PASS = 'GUEST_ARK_HARDWARE_PASS'
ACCEPTANCE_PASS = 'GUEST_ACCEPTANCE_PASS'
SDK_PASS = 'SDK_EXAMPLES_PASS'
SDK_EXAMPLES = TOOLS / 'guest_test_support/sdk_examples'

RUNTIME_BINARIES = ('libcef.so', 'alloy_guest_host', 'alloy_guest_engine',
                    'alloy_guest_media_consumer')
UNIT_ROWS = {
    'alloy_guest_lock_unittests': (1, 2, 3, 4),
    'alloy_guest_session_unittests': (3, 4, 5, 8),
    'alloy_guest_certificate_unittests': (5,),
    'alloy_guest_certificate_client_unittests': (5,),
    'alloy_guest_devtools_core_unittests': (5,),
    'alloy_guest_devtools_unittests': (5,),
    'alloy_guest_stream_unittests': (4, 6, 7, 8),
    'alloy_guest_media_unittests': (4, 6, 7),
    'alloy_guest_gpu_lease_unittests': (4, 6, 7),
    'alloy_gpu_unittests': (4, 6, 7),
    'alloy_guest_integration_unittests': (5, 8),
    'alloy_guest_accessibility_unittests': (9,),
    'alloy_guest_accessibility_client_unittests': (9,),
    'alloy_page_accessibility_unittests': (9,),
    'alloy_capture_unittests': (8,),
    'alloy_video_constraints_unittests': (8,),
    'alloy_video_capture_endpoint_unittests': (8,),
    'alloy_guest_acceptance_unittests': (10,),
    **dict.fromkeys((
        'alloy_site_records_unittests', 'alloy_dom_storage_unittests', 'alloy_visited_link_unittests',
        'alloy_api_compatibility_unittests', 'alloy_navigation_mock_unittests',
        'alloy_h3_owner_unittests', 'alloy_web_bundle_retirement_unittests',
        'alloy_network_ipc_retirement_unittests', 'alloy_network_fanout_unittests',
        'alloy_loader_retirement_unittests', 'alloy_service_transport_retirement_unittests',
        'alloy_quic_retirement_unittests', 'alloy_network_retirement_unittests',
        'alloy_no_disk_owner_unittests', 'alloy_guard_unittests', 'alloy_traffic_unittests',
        'alloy_permission_lifecycle_unittests', 'alloy_record_indexeddb_unittests',
        'alloy_certificate_address_unittests', 'alloy_download_unittests',
    ), (5,)),
}


@dataclass(frozen=True)
class Probe:
    name: str
    rows: tuple
    script: str
    args: tuple
    markers: tuple


def selection_probes(script, rows, selections):
    return tuple(Probe(f'{script}-{selection}', rows, f'guest_{script}_probe.py',
                       ('--out', '{out}', '--evidence', '{case}', '--check', selection),
                        (marker,)) for selection, marker in selections.items())


MEMORY_CHECKS = (
    'memory-navigation-and-sharing', 'memory-independent-context-isolation',
    'memory-and-stateless-mixed-contexts', 'memory-reference-outlives-all-browsers',
    'memory-native-context-retirement', 'memory-gone-after-native-retirement',
    'memory-context-http-cache', 'memory-context-no-added-paths',
)
STATELESS_CHECKS = (
    'default-file-api-disabled', 'storage-admission', 'document-permission-grant',
    'same-document-network', 'cross-document-network', 'document-permission-boundary',
    'document-view-zoom', 'document-media-identity', 'document-noise-identity',
    'url-only-back-forward', 'expired-permission-callback', 'tls-session-boundary',
    'tab-close-stack', 'osr-datalist-parity', 'native-history-flags',
    'http-cache-refetched', 'no-files-beyond-baseline',
)
PROFILE_CASES = {
    'profile-memory': {'memory': MEMORY_CHECKS},
    'profile-stateless': dict.fromkeys(('keep', 'cut'), STATELESS_CHECKS),
}


PROBES = (
    Probe('lock', (1, 2, 3, 4, 5), 'guest_lock_probe.py',
          ('--out', '{out}', '--check', 'all', '--evidence', '{case}',
           '--expected-hostname', '{host}'), ('GUEST_LOCK_PASS',)),
    Probe('lifetime', (3, 4), 'guest_lifetime_probe.py',
          ('--evidence', '{case}'), ('GUEST_LIFETIME_PASS',)),
    Probe('lifetime-sdk', (3, 4), 'guest_lifetime_sdk_probe.py',
          ('--out', '{out}', '--evidence', '{case}'), ('GUEST_LIFETIME_SDK_PASS',)),
    Probe('desktop', (3, 4), 'guest_desktop_probe.py',
          ('--out', '{out}', '--evidence', '{case}', '--cpu'), ('GUEST_DESKTOP_ISOLATION_PASS',)),
    Probe('developmental', (3, 4), 'guest_developmental_probe.py',
          ('--out', '{out}', '--evidence', '{case}'), ('GUEST_DEVELOPMENTAL_ROUTE_PASS',)),
    Probe('scratch', (4,), 'guest_scratch_probe.py',
          ('--out', '{out}', '--evidence', '{case}'), ('GUEST_PRIVATE_SCRATCH_PASS',)),
    *selection_probes('session', (4,), {'recovery': 'GUEST_RECOVERY_PASS'}),
    *selection_probes('stream', (4,), {'cross-site-crash': STREAM_PASS}),
    *selection_probes('session', (5,), {
        'foundation': 'GUEST_FOUNDATION_PASS', 'smoke': 'GUEST_SMOKE_PASS',
        'blocking': 'GUEST_BLOCKING_PASS', 'navigation-pair': 'GUEST_NAVIGATION_PAIR_PASS',
        'navigation-identical': 'GUEST_NAVIGATION_IDENTICAL_PASS',
        'navigation-controls': 'GUEST_NAVIGATION_CONTROLS_PASS',
    }),
    *selection_probes('integration', (5, 8), {
        'files': 'GUEST_FILES_PASS', 'file-handles': 'GUEST_FILE_HANDLES_PASS',
        'native-grants-unit': 'GUEST_NATIVE_GRANTS_PASS',
    }),
    *(Probe(f'profile-{name}', (5,), 'profile_probe.py', ('--out', '{out}', '--check', name),
            markers) for name, markers in {
        'core': ('PASS profile-core-api',),
        'memory': tuple(f'PASS {check}' for check in MEMORY_CHECKS),
        'stateless': tuple(f'PASS {check} {mode}' for mode, checks in
                           PROFILE_CASES['profile-stateless'].items() for check in checks),
        'encrypted': ('PASS encrypted-native-read',),
        'delete': ('PASS encrypted-native-after-all-live',),
        'keyring': ('PASS profile-keyring',),
    }.items()),
    Probe('certificates', (5,), 'guest_certificate_probe.py',
          ('--out', '{out}', '--evidence', '{case}'), ('GUEST_CERTIFICATE_PASS',)),
    Probe('certificate-handler', (5,), 'guest_certificate_handler_probe.py',
          ('--out', '{out}', '--evidence', '{case}'), ('GUEST_CERTIFICATE_HANDLER_PASS',)),
    Probe('devtools', (5,), 'guest_devtools_probe.py',
          ('--out', '{out}', '--evidence', '{case}'), ('GUEST_DEVTOOLS_PASS',)),
    Probe('adverts', (5,), 'guest_adverts_probe.py',
          ('--out', '{out}', '--evidence', '{case}'), ('GUEST_ADVERTS_PASS',)),
    Probe('profile-store', (5,), 'profile_store_probe.py', ('--out', '{out}'), ('PASS profile-core-api',)),
    Probe('regular-downloads', (5,), 'regular_download_probe.py',
          ('--out', '{out}', '--evidence', '{case}'), ('REGULAR_DOWNLOADS_PASS',)),
    Probe('filter-pages', (5,), 'filter_page_probe.py',
          ('--out', '{out}', '--evidence', '{case}'), ('FILTER_PAGES_PASS',)),
    Probe('request-loss', (5,), 'request_loss_probe.py',
          ('--out', '{out}', '--evidence', '{case}'), ('REQUEST_LOSS_PASS',)),
    Probe('regular-devtools', (5,), 'regular_devtools_probe.py',
          ('--out', '{out}', '--evidence', '{case}'), ('REGULAR_DEVTOOLS_PASS',)),
    Probe('regular-pages', (5,), 'regular_page_probe.py',
          ('--out', '{out}', '--evidence', '{case}'), ('REGULAR_PAGES_PASS',)),
    Probe('regular-answers', (5,), 'regular_answers_probe.py',
          ('--out', '{out}', '--evidence', '{case}'), ('REGULAR_ANSWERS_PASS',)),
    Probe('store-inventory', (5,), 'store_inventory_probe.py', ('--out', '{out}'), ('PASS store-inventory',)),
    Probe('keyring', (5,), 'test_keyring.py',
          ('--root', '{case}/keyring', '--', sys.executable, '{tools}/keyring_probe.py',
           '--session', '{out}', '{case}'), ('PASS keyring-session-consumers',)),
    Probe('combined', (5,), 'guest_acceptance_combined.py',
          ('--out', '{out}', '--evidence', '{case}'), ('GUEST_COMBINED_PASS',)),
    *selection_probes('stream', (6,), {'frames': STREAM_PASS}),
    Probe('gpu-fault', (6,), 'run_guest_gpu_fault.py',
          ('{out}/alloy_guest_gpu_lease_unittests', '--render-node', '{render_node}'),
          ('GuestGpuNativeFault.AllocatorReceivesExactOpenRenderDeviceBeforeFailure',)),
    *selection_probes('media', (7,), {
        'pcm': 'GUEST_PCM_SOURCE_PASS', 'pcm-stress': 'GUEST_PCM_SOURCE_PASS',
        'av-input': 'GUEST_CPU_AV_PASS',
    }),
    Probe('quiet', (4, 7), 'guest_quiet_probe.py',
          ('--out', '{out}', '--evidence', '{case}'), ('GUEST_QUIET_PASS',)),
    Probe('media-video', (6,), 'guest_media_probe.py',
          ('--out', '{out}', '--evidence', '{case}', '--check', 'video', '--source', 'local'),
          ('GUEST_CPU_VIDEO_DATA',)),
    Probe('native-input', (7, 8), 'guest_input_probe.py',
          ('--guest-out', '{out}', '--evidence', '{case}', '--expected-hostname', '{host}'),
          ('GUEST_NATIVE_INPUT_PASS',)),
    *selection_probes('stream', (6, 8), {'window-open': STREAM_PASS}),
    *selection_probes('stream', (8,), {'input': STREAM_PASS}),
    *selection_probes('integration', (8,), {
        'ui': 'GUEST_INTEGRATION_PASS', 'close-racing-ui': 'GUEST_CLOSE_RACING_UI_PASS',
        'dialogs': 'GUEST_DIALOGS_PASS',
    }),
    Probe('capture', (8,), 'guest_capture_probe.py',
          ('--out', '{out}', '--evidence', '{case}'), ('GUEST_CAPTURE_PASS',)),
    Probe('accessibility', (9,), 'guest_accessibility_probe.py',
          ('--out', '{out}', '--evidence', '{case}', '--check', 'all'), ('GUEST_AX_PASS', 'GUEST_ORCA_PASS')),
    Probe('recording', (10,), 'guest_test_support/recording/run.py',
          ('--out', '{out}', '--evidence', '{case}'), ('GUEST_T1000_OVERLAY_PASS',)),
)

PACKAGE_PROBE = Probe('apparmor', (3,), 'guest_lock_probe.py',
                      ('--out', '{out}', '--check', 'package', '--evidence', '{case}',
                       '--expected-hostname', '{host}'), ('GUEST_LOCK_PASS',))


def cpu_requirements():
    requirements = {row: {} for row in range(1, 11)}
    for target, rows in UNIT_ROWS.items():
        for row in rows:
            requirements[row][target] = ('UNIT_PASS',)
    for probe in PROBES:
        for row in probe.rows:
            requirements[row][probe.name] = probe.markers
    return requirements


GPU_CHECKS = {
    'gpu-recovery': ('GUEST_GPU_RECOVERY_PASS',),
    'gpu-exhaustion': ('GUEST_GPU_EXHAUSTION_PASS',),
}
ARK_STREAM_CHECKS = {f'stream-{check}': (STREAM_PASS,) for check in GPU_STREAM_CHECKS}
REQUIRED = {
    'cpu': cpu_requirements(),
    'package': {3: {PACKAGE_PROBE.name: PACKAGE_PROBE.markers}},
    'ark': {4: GPU_CHECKS,
            6: {'protected-video': ('ARK_PROTECTED_VIDEO_PASS',), **GPU_CHECKS, **ARK_STREAM_CHECKS},
            7: {'live-av-input': ('ARK_LIVE_AV_INPUT_PASS',)}},
}

STATUSES = {'cpu': CPU_COMPLETE, 'package': PACKAGE_PASS, 'ark': ARK_PASS}
BUILD_TARGETS = (
    'libcef', 'libcef_dll_wrapper', 'alloy_guest_host', 'alloy_guest_engine',
    'alloy_guest_sdk_consumer', 'alloy_guest_stream_consumer', 'alloy_guest_media_consumer',
    'alloy_guest_accessibility_consumer', 'alloy_guest_integration_consumer',
    'alloy_guest_devtools_consumer', 'alloy_regular_input_probe',
    'alloy_guest_render_grant_fixture', 'alloy_native_grants_unittests', 'cefclient',
    'leveldb_leveldbutil', 'alloy_profile_cpp_consumer', 'alloy_keyring_consumer',
    'alloy_encrypted_context_consumer', 'alloy_encrypted_record_delete_consumer',
    'alloy_guest_settings_consumer', 'alloy_local_state_consumer', 'alloy_site_settings_consumer',
    *UNIT_ROWS,
)
# Programs that some runner under tools/tests builds or expects, and that no build target and
# no probe of this file compiles.
REFERENCE_PROGRAMS = tuple(sorted(path for pattern in (
    'tests/*.c', 'tests/*.cc', 'testdata/reference-*.c', 'testdata/reference-*.cc', 'testdata/presentation-timing.cc',
) for path in TOOLS.glob(pattern)))
UNIT_GUARD_LOG_SWITCHES = {
    'alloy_api_compatibility_unittests': '--alloy-test-log-dir',
    'alloy_navigation_mock_unittests': '--alloy-mock-log-dir',
}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def valid_digest(value, lengths=(64,)):
    return isinstance(value, str) and len(value) in lengths and bool(re.fullmatch('[0-9a-f]+', value))


def validate_identity(identity):
    source = identity.get('source', {})
    binaries = identity.get('binaries', {})
    require(source.get('dirty') is False and
            valid_digest(source.get('commit'), (40, 64)) and valid_digest(source.get('tree'), (40, 64)) and
            valid_digest(source.get('sha256')), 'Invalid or dirty source identity')
    require(identity.get('configuration') in ('Verify_Alloy', 'Release_Alloy') and
            valid_digest(identity.get('apply_fingerprint')) and
            valid_digest(identity.get('cef_api_hash'), (40, 64)), 'Invalid build identity')
    require(set(binaries) == set(RUNTIME_BINARIES) and all(map(valid_digest, binaries.values())),
            'Incomplete runtime binary identity')


def validate_receipt(kind, receipt):
    require(receipt.get('schema') == 1 and receipt.get('kind') == kind and
            receipt.get('status') == STATUSES[kind], f'{kind} receipt is incomplete')
    validate_identity(receipt.get('identity', {}))
    if kind == 'cpu':
        sdk = receipt.get('sdk_examples', {})
        require(sdk.get('status') == 'pass' and sdk.get('markers') == [SDK_PASS]
                and valid_digest(sdk.get('evidence_sha256'))
                and sdk.get('cef_api_hash') == receipt['identity']['cef_api_hash'] == SDK_API_HASH,
                'CPU receipt is missing matching public SDK example evidence')
    rows = receipt.get('rows', {})
    require(set(rows) == {str(number) for number in REQUIRED[kind]}, f'{kind} row set mismatch')
    for number, checks in REQUIRED[kind].items():
        proven = rows[str(number)]
        require(set(proven) == set(checks),
                f'{kind} row {number} required check set mismatch: '
                f'missing={sorted(checks.keys() - proven.keys())}, '
                f'unexpected={sorted(proven.keys() - checks.keys())}')
        for name, markers in checks.items():
            actual = proven[name]
            require(actual.get('status') == 'pass', f'{kind} row {number}: {name} did not pass')
            require(valid_digest(actual.get('evidence_sha256')), f'{name} has no evidence digest')
            observed = actual.get('markers', [])
            require(isinstance(observed, list) and sorted(observed) == sorted(markers),
                    f'{name} must report {", ".join(markers)}')


def assemble(cpu, package, ark):
    rows = {}
    for kind, receipt in [('cpu', cpu), ('package', package), ('ark', ark)]:
        validate_receipt(kind, receipt)
        require(receipt['identity'] == cpu['identity'], f'{kind} identity differs from CPU receipt')
        for number, checks in receipt['rows'].items():
            rows.setdefault(number, {}).update(checks)
    require(set(rows) == {str(number) for number in range(1, 11)}, 'Missing design-2 row')
    return dict(schema=1, status=ACCEPTANCE_PASS, identity=cpu['identity'], rows=rows,
                sdk_examples=cpu['sdk_examples'])


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def save(path, data):
    temporary = path.with_suffix('.new')
    temporary.write_text(json.dumps(data, indent=2, sort_keys=True) + '\n')
    temporary.replace(path)


def read(path):
    return json.loads(path.read_text())


def output(command, cwd=WORK):
    return subprocess.check_output(command, cwd=cwd, text=True).strip()


def file_identity(path):
    mode = path.lstat().st_mode
    if stat.S_ISLNK(mode):
        return dict(sha256=hashlib.sha256(os.fsencode(path.readlink())).hexdigest(), mode='120000')
    require(stat.S_ISREG(mode), f'Unexpected source file type: {path}')
    return dict(sha256=digest(path), mode='100755' if mode & stat.S_IXUSR else '100644')


def git_source_manifest(root):
    require(output(['git', 'rev-parse', '--show-toplevel'], root) == str(root),
            'Deliver an exact Git checkout at repo/ for acceptance')
    status = output(['git', 'status', '--porcelain=v1', '--untracked-files=all'], root)
    require(not status, f'Acceptance requires a clean checkout: {status}')
    commit = output(['git', 'rev-parse', 'HEAD'], root)
    tree = output(['git', 'rev-parse', f'{commit}^{{tree}}'], root)
    tracked = subprocess.check_output(['git', 'ls-files', '-z', '--stage'], cwd=root)
    files = {}
    for entry in tracked.split(b'\0')[:-1]:
        metadata, name = entry.split(b'\t', 1)
        mode, _, stage = metadata.decode('ascii').split()
        name = os.fsdecode(name)
        info = file_identity(root / name)
        require(stage == '0' and mode == info['mode'], f'Source mode mismatch: {name}')
        files[name] = info
    require(output(['git', 'status', '--porcelain=v1', '--untracked-files=all'], root) == '' and
            output(['git', 'rev-parse', 'HEAD'], root) == commit, 'Checkout changed while reading source')
    return dict(schema=1, commit=commit, tree=tree, dirty=False, files=files)


def manifest_identity(manifest):
    file_table = json.dumps(manifest['files'], sort_keys=True, separators=(',', ':')).encode()
    return dict(commit=manifest['commit'], tree=manifest['tree'], dirty=False,
                sha256=hashlib.sha256(file_table).hexdigest())


def walk_error(error):
    raise error


def verify_source_manifest(root, manifest):
    require(manifest.get('schema') == 1 and manifest.get('dirty') is False and
            valid_digest(manifest.get('commit'), (40, 64)) and valid_digest(manifest.get('tree'), (40, 64)),
            'Source manifest must identify a clean Git commit and tree')
    expected = manifest.get('files')
    require(isinstance(expected, dict) and bool(expected), 'Source manifest has no file entries')
    actual = {}
    for directory, subdirs, filenames in os.walk(root, followlinks=False, onerror=walk_error):
        folder = Path(directory)
        links = [name for name in subdirs if (folder / name).is_symlink()]
        for name in filenames + links:
            path = folder / name
            actual[path.relative_to(root).as_posix()] = file_identity(path)
    missing = sorted(expected.keys() - actual.keys())
    unexpected = sorted(actual.keys() - expected.keys())
    modified = sorted(key for key in expected.keys() & actual.keys() if expected[key] != actual[key])
    require(not (missing or unexpected or modified),
            f'Source delivery mismatch: missing={missing}, unexpected={unexpected}, modified={modified}')
    return manifest_identity(manifest)


def source_identity(manifest_path):
    git = REPO / '.git'
    if git.exists() or git.is_symlink():
        identity = manifest_identity(git_source_manifest(REPO))
        if manifest_path:
            require(manifest_identity(read(manifest_path)) == identity,
                    'Source manifest differs from the clean Git checkout')
        return identity
    require(manifest_path is not None, 'A .git-free delivery requires --source-manifest')
    return verify_source_manifest(REPO, read(manifest_path))


def library_api_hash(out):
    library = ctypes.CDLL(str(out / 'libcef.so'))
    api_hash = library.cef_api_hash
    api_hash.argtypes = [ctypes.c_int, ctypes.c_int]
    api_hash.restype = ctypes.c_char_p
    return api_hash(999999, 0).decode('ascii')


def machine_versions():
    dri = {}
    for node in sorted(Path('/sys/class/drm').glob('renderD*')):
        device = node / 'device'
        dri[node.name] = (device / 'uevent').read_text().strip().splitlines()
        driver = (device / 'driver').resolve()
        version = driver / 'module/version'
        if version.is_file():
            dri[node.name].append('DRIVER_VERSION=' + version.read_text().strip())
    return dict(kernel=platform.uname()._asdict(), os=Path('/etc/os-release').read_text(),
                render_drivers=dri, ffmpeg=output(['ffmpeg', '-version']),
                userspace_drivers=output(['dpkg-query', '-W', 'libgbm1', 'libdrm2', 'libegl-mesa0']))


def run_logged(command, log, env=None, *, pass_fds=()):
    env = dict(os.environ if env is None else env, PYTHONDONTWRITEBYTECODE='1')
    with log.open('x') as stream:
        print('COMMAND', json.dumps(list(map(str, command))), file=stream, flush=True)
        result = subprocess.run(command, cwd=WORK, env=env, stdout=stream, stderr=subprocess.STDOUT,
                                pass_fds=pass_fds)
    require(result.returncode == 0, f'exit {result.returncode}: {log}')
    return log.read_text(errors='replace')


def validate_sdk_dependencies(log, source, sdk, cwd):
    # -MMD lists only non-system headers, including quoted and absolute includes.
    _, colon, dependencies = log.read_text().replace('\\\n', ' ').partition(':')
    paths = {(cwd / name).resolve() for name in shlex.split(dependencies)}
    require(colon and source in paths and len(paths) > 1, f'Incomplete SDK dependencies: {log}')
    private = sorted(path for path in paths - {source} if not path.is_relative_to(sdk / 'include'))
    require(not private, f'Private SDK includes in {source.name}: {private}')


def sdk_example_hash(text, log):
    hashes = re.findall(r'^SDK_EXAMPLE_PASS ([^\s]+)$', text, re.M)
    require(hashes == [SDK_API_HASH], f'Expected SDK API hash {SDK_API_HASH}, got {hashes}: {log}')
    return hashes[0]


def check_sdk_exclusions(out, sdk, evidence, env):
    results = {}
    for base in EXCLUDED_CEF_HEADERS:
        for compiler, language, header in (
            ('c++', 'c++', f'include/{base}.h'),
            ('cc', 'c', f'include/capi/{base}_capi.h'),
        ):
            command = [compiler, '-fsyntax-only', '-x', language, '-I', str(sdk), '-']
            result = subprocess.run(command, input=f'#include "{header}"\n',
                                    cwd=sdk, env=dict(env, LC_ALL='C'), text=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            log = evidence / (Path(header).stem + '.log')
            log.write_text(f'COMMAND {json.dumps(command)}\n{result.stdout}')
            require(not (sdk / header).exists() and result.returncode == 1 and
                    f'{header}: No such file or directory' in result.stdout,
                    f'Expected unavailable SDK header {header}: {log}')
            results[header] = digest(log)

    lib = out / 'libcef.so'
    log = evidence / 'exports.log'
    exports = run_logged(['nm', '-D', '--format=posix', lib], log, env)
    symbols = {line.split()[0].partition('@')[0] for line in exports.splitlines()[1:] if line}
    leaked = set(EXCLUDED_CEF_SYMBOLS) & symbols
    require(not leaked, f'Excluded CEF symbols exported: {sorted(leaked)}: {log}')
    return dict(headers=results, symbols=list(EXCLUDED_CEF_SYMBOLS), exports_sha256=digest(log))


def run_sdk_examples(out, evidence):
    env = {key: os.environ[key] for key in ('PATH', 'TMPDIR', 'LANG') if key in os.environ}
    env['LD_LIBRARY_PATH'] = str(out)
    observations = {}
    with tempfile.TemporaryDirectory(prefix='guest-sdk-') as directory:
        sdk = Path(directory)
        stage_sdk_headers(out, sdk)
        for language, suffix in (('c', '.c'), ('cpp', '.cc')):
            case = evidence / language
            case.mkdir()
            source = sdk / ('guest_settings' + suffix)
            shutil.copyfile(SDK_EXAMPLES / source.name, source)
            binary = sdk / ('guest-settings-' + language)
            dependencies = case / (source.stem + '.d')
            if language == 'c':
                run_logged(['cc', '-std=c11', '-DCEF_API_VERSION=CEF_EXPERIMENTAL',
                            '-I', sdk, '-MMD', '-MF', dependencies, source,
                            out / 'libcef.so', '-o', binary], case / 'build.log', env)
                cwd = WORK
            else:
                compile_consumer(source, binary, out, case, sdk_root=sdk, env=env)
                dependencies.with_suffix('.o').unlink()
                cwd = out.parents[1]
            validate_sdk_dependencies(dependencies, source, sdk, cwd)
            log = case / 'run.log'
            observations[language] = dict(cef_api_hash=sdk_example_hash(run_logged([binary], log, env), log),
                                          source_sha256=digest(source), dependencies_sha256=digest(dependencies),
                                          build_sha256=digest(case / 'build.log'), run_sha256=digest(log))
        excluded = evidence / 'exclusions'
        excluded.mkdir()
        exclusions = check_sdk_exclusions(out, sdk, excluded, env)
    result = evidence / 'sdk-examples.json'
    save(result, dict(configuration=out.name, libcef_sha256=digest(out / 'libcef.so'),
                      examples=observations, exclusions=exclusions))
    print(SDK_PASS, flush=True)
    return dict(passing((SDK_PASS,), result), cef_api_hash=SDK_API_HASH)


def runtime_digests(out):
    return {name: digest(out / name) for name in RUNTIME_BINARIES}


def prepare(out, evidence, targets, manifest_path, *, lock_fd):
    source = source_identity(manifest_path)
    report = evidence / 'alloy-apply.json'
    run_logged([sys.executable, TOOLS / 'alloy_apply.py', '--root', WORK / 'src', '--report', report],
               evidence / 'apply.log')
    configuration = 'verify' if out.name == 'Verify_Alloy' else 'release'
    build = [sys.executable, TOOLS / 'alloy_build.py', '--config', configuration,
             '--runtime-lock-fd', str(lock_fd)]
    for target in targets:
        build += ['--target', target]
    run_logged(build, evidence / 'build.log', pass_fds=(lock_fd,))
    apply = read(report)
    state = read(WORK / 'apply-state/state.json')
    require(apply['unresolved'] == 0 and state['mode'] == 'full' and 'pending' not in state,
            'The source composition is incomplete')
    require(source_identity(manifest_path) == source, 'Source changed while building')
    identity = dict(source=source, configuration=out.name, apply_fingerprint=state['fingerprint'],
                    cef_api_hash=library_api_hash(out),
                     binaries=runtime_digests(out))
    validate_identity(identity)
    save(evidence / 'manifest.json', dict(identity=identity, machine=machine_versions(),
         alloy_apply_report=apply, alloy_apply_report_sha256=digest(report),
         unit_and_consumer_sha256={name: digest(out / name) for name in targets
                                  if (out / name).is_file()}))
    return identity


def passing(markers, evidence_path):
    return dict(status='pass', markers=list(markers), evidence_sha256=digest(evidence_path))


def profile_run_proof(probe, case, out, text):
    paths = re.findall(r'^PROFILE_EVIDENCE (.+)$', text, re.M)
    require(len(paths) == 1, f'{probe.name} must report one result directory')
    root = Path(paths[0]).resolve(strict=True)
    require(root.parent == WORK / 'evidence' and root.name.startswith(f'{probe.name}-{out.name}-'),
            f'{probe.name} reported an unexpected result directory: {root}')
    source = root / 'result.json'
    result = read(source)
    expected = PROFILE_CASES[probe.name]
    require(result.get('pass_') is True and result.get('config') == out.name and
            sorted(row.get('mode', '') for row in result.get('results', [])) == sorted(expected),
            f'{probe.name} result did not pass with modes {", ".join(expected)}: {source}')
    for row in result['results']:
        require(row.get('normal_shutdown') is True and
                sorted(row.get('checks', [])) == sorted(expected[row['mode']]),
                f'{probe.name} result has incomplete {row["mode"]} checks: {source}')
    case.mkdir()
    retained = case / 'result.json'
    shutil.copyfile(source, retained)
    return passing(probe.markers, retained)


def run_probe(probe, evidence, context, env):
    log = evidence / (probe.name + '.log')
    case = evidence / probe.name
    values = dict(context, case=case)
    command = [sys.executable, TOOLS / probe.script, *(arg.format_map(values) for arg in probe.args)]
    if probe.name == 'session-blocking':
        command += ['--alloy-data-dir', context['alloy_data_dir']]
    if probe.name == 'capture' and context['strace']:
        command += ['--strace', context['strace']]
    if probe.name == 'keyring':
        case.mkdir()
    text = run_logged(command, log, env)
    for marker in probe.markers:
        if probe.name == 'gpu-fault':
            # This driver already requires an actual gtest OK receipt, not a
            # skipped/no-tests run; only recognize a result line here as well.
            pattern = r'^\[ +OK +\] ' + re.escape(marker) + r' \('
        else:
            pattern = '^' + re.escape(marker) + r'(?: |$)'
        require(re.search(pattern, text, re.M), f'{probe.name} missing {marker}: {log}')
    if probe.name in PROFILE_CASES:
        return profile_run_proof(probe, case, context['out'], text)
    if probe.name == 'media-video':
        result = read(case / 'result.json')
        require(result.get('available') is True and all(result.get(key, 0) > 0 for key in (
            'delivered_unique', 'presented_unique', 'recorded_unique')),
            f'CPU video consumer did not observe playback: {case / "result.json"}')
    if probe.name == 'integration-native-grants-unit':
        summary = case / 'native-grants-summary.json'
        validate_unit_summary(read(summary), summary)
        return passing(probe.markers, summary)
    return passing(probe.markers, log)


def validate_unit_summary(summary, path):
    required = set(summary['all_tests']) - set(summary['disabled_tests'])
    iterations = summary['per_iteration_data']
    require(required and len(iterations) == 1, f'Unit suite did not run one nonempty iteration: {path}')
    actual = iterations[0]
    missing = sorted(required - actual.keys())
    failed = sorted(name for name, attempts in actual.items()
                    if [attempt.get('status') for attempt in attempts] != ['SUCCESS'])
    require(not (missing or failed),
            f'Units missing, failed or skipped in {path}: missing={missing}, failed={failed}')


def run_unit(target, out, log, env):
    summary = log.with_suffix('.json')
    command = [out / target, '--test-launcher-retry-limit=0',
               '--test-launcher-print-test-stdio=always', '--ozone-platform=headless',
               f'--test-launcher-summary-output={summary}']
    if switch := UNIT_GUARD_LOG_SWITCHES.get(target):
        command.append(f'{switch}={log.with_suffix(".guard")}')
    if target == 'alloy_guest_lock_unittests':
        command[:0] = ['bash', TOOLS / 'run_guest_lock_unittests.sh']
    if target == 'alloy_site_records_unittests':
        command[:0] = [sys.executable, TOOLS / 'test_keyring.py', '--root',
                       log.with_suffix('.keyring'), '--']
    run_logged(command, log, env)
    validate_unit_summary(read(summary), summary)
    return passing(('UNIT_PASS',), summary)


def add_proof(rows, numbers, name, proof):
    for number in numbers:
        rows.setdefault(str(number), {})[name] = proof


def cpu_rows(out, evidence, context):
    rows = {}
    env = dict(os.environ, LD_LIBRARY_PATH=str(out), PYTHONPATH=str(TOOLS),
               ALLOY_TEST_RENDER_NODE=str(context['render_node']))
    for target, numbers in UNIT_ROWS.items():
        proof = run_unit(target, out, evidence / (target + '.log'), env)
        add_proof(rows, numbers, target, proof)
        save(evidence / 'observed-rows.json', rows)
    for probe in PROBES:
        proof = run_probe(probe, evidence, context, env)
        add_proof(rows, probe.rows, probe.name, proof)
        save(evidence / 'observed-rows.json', rows)
    return rows


def ark_rows(identity, bundle, results, evidence):
    metadata = verify_bundle(bundle)
    require(metadata.get('acceptance_identity') == identity and
            all(metadata.get('runtime_sha256', {}).get(name) == sha and
                digest(bundle / 'runtime' / name) == sha for name, sha in identity['binaries'].items()),
            'Ark bundle runtime identity does not match this build')
    summary = read(results / 'summary.json')
    require(summary.get('acceptance_identity') == identity and
            summary.get('bundle_sha256') == digest(bundle / 'SHA256SUMS'),
            'Ark run did not use the specified bundle')
    stages = summary.get('stages', {})
    require(summary.get('full_acceptance') is True and summary.get('passed') is True and
            summary.get('status') == 'PASS' and summary.get('mode') == 'full' and
            set(stages) == {'short', 'sustained'} and
            all(stage.get('passed') is True for stage in stages.values()),
            'Ark receipt requires the passing short and sustained consumer runs')
    hardware = read(results / 'hardware.json')
    gpu = hardware.get('gpu') or {}
    require(str(gpu.get('pci_id')).lower() == '8086:e212' and gpu.get('driver') == 'xe',
            'Ark receipt requires the Arc Pro B50 on xe')
    audio = hardware.get('audio_output', {})
    require(audio.get('name', '').startswith('alsa_output.') and 'Realtek ALC269VC' in audio.get('codecs', []),
            'Ark receipt requires the Realtek ALC269VC ALSA audio output')
    for name in ('summary.json', 'hardware.json'):
        shutil.copyfile(results / name, evidence / name)
    summary_path = evidence / 'summary.json'
    rows = {
        '4': {},
        '6': {'protected-video': passing(REQUIRED['ark'][6]['protected-video'], summary_path)},
        '7': {'live-av-input': passing(REQUIRED['ark'][7]['live-av-input'], summary_path)},
    }
    for name, markers in GPU_CHECKS.items():
        proof = gpu_run_proof(name, markers, results / name, evidence, identity, summary, hardware)
        rows['4'][name] = proof
        rows['6'][name] = proof
    for name in ARK_STREAM_CHECKS:
        rows['6'][name] = stream_run_proof(name, results / name, evidence, identity, summary, gpu)
    return rows


def stream_run_proof(name, source, evidence, identity, summary, gpu):
    receipt_path = source / 'receipt.json'
    result_path = source / 'result.json'
    receipt = read(receipt_path)
    check = name.removeprefix('stream-')
    require(receipt.get('schema') == 1 and receipt.get('status') == 'pass' and
            (receipt.get('marker'),) == ARK_STREAM_CHECKS[name] and
            receipt.get('identity') == identity and receipt.get('bundle_sha256') == summary['bundle_sha256'] and
            receipt.get('gpu') == gpu and receipt.get('result_sha256') == digest(result_path),
            f'Invalid or mismatched {name} hardware receipt')
    result = read(result_path)
    require(result.get('check') == check and result.get('status') == 'passed' and
            result.get('cases') == [dict(case=check, status='passed')],
            f'{name} does not show the required passing stream case')
    copied = evidence / name
    copied.mkdir()
    for path in (receipt_path, result_path):
        shutil.copyfile(path, copied / path.name)
    return passing(ARK_STREAM_CHECKS[name], copied / receipt_path.name)


def gpu_run_proof(name, markers, source, evidence, identity, summary, hardware):
    receipt_path = source / 'receipt.json'
    receipt = read(receipt_path)
    exhaust = name == 'gpu-exhaustion'
    require(receipt.get('schema') == 1 and receipt.get('status') == 'pass' and
            receipt.get('exhaust') is exhaust and (receipt.get('marker'),) == markers and
            receipt.get('identity') == identity and receipt.get('bundle_sha256') == summary['bundle_sha256'] and
            receipt.get('gpu') == hardware['gpu'] and
            receipt.get('audio_output', {}).get('name') == hardware['audio_output']['name'],
            f'Invalid or mismatched {name} hardware receipt')
    for filename in ('measured', 'injected'):
        require(digest(source / (filename + '.json')) == receipt.get(filename + '_sha256'),
                f'{name} {filename} evidence hash mismatch')
    measured = read(source / 'measured.json')
    kills = read(source / 'injected.json')
    require(measured['exhaust'] is exhaust and measured['first']['gpu'] is True and
            measured['cpu']['gpu'] is False and len(kills) == (3 if exhaust else 1) and
            all(row.get('role') == 'gpu-process' for row in kills) and
            (measured['recovered'] is None if exhaust else measured['recovered']['gpu'] is True),
            f'{name} does not show the required GPU loss and picture outcomes')
    copied = evidence / name
    copied.mkdir()
    for filename in ('receipt.json', 'measured.json', 'injected.json'):
        shutil.copyfile(source / filename, copied / filename)
    return passing(markers, copied / 'receipt.json')


def complete_receipt(kind, identity, rows, out, evidence, manifest_path, *, sdk_examples=None):
    current = runtime_digests(out)
    changed = [name for name, sha in identity['binaries'].items() if current[name] != sha]
    require(not changed, f'Runtime changed while running acceptance: {", ".join(changed)}')
    require(source_identity(manifest_path) == identity['source'], 'Source changed while running acceptance')
    receipt = dict(schema=1, kind=kind, status=STATUSES[kind], identity=identity, rows=rows)
    if sdk_examples is not None:
        receipt['sdk_examples'] = sdk_examples
    validate_receipt(kind, receipt)
    save(evidence / 'receipt.json', receipt)
    print(receipt['status'], flush=True)


def check_reference_programs(out, evidence):
    logs = evidence / 'reference-programs'
    logs.mkdir()
    broken = [path.name for path in REFERENCE_PROGRAMS if not check_program(path, out, logs / (path.name + '.log'))]
    require(not broken, f'Programs that no longer compile: {", ".join(broken)}; see {logs}')


def run_runtime_check(args, out, evidence, lock_fd):
    host = platform.node()
    context = dict(out=out, host=host, tools=TOOLS, alloy_data_dir=args.alloy_data_dir.resolve(),
                   render_node=args.render_node, strace=args.strace)
    if args.check == 'cpu':
        identity = prepare(out, evidence, BUILD_TARGETS, args.source_manifest, lock_fd=lock_fd)
        check_reference_programs(out, evidence)
        sdk_dir = evidence / 'sdk-examples'
        sdk_dir.mkdir()
        sdk_examples = run_sdk_examples(out, sdk_dir)
        complete_receipt('cpu', identity, cpu_rows(out, evidence, context), out, evidence,
                         args.source_manifest, sdk_examples=sdk_examples)
    elif args.check == 'package':
        targets = ('alloy_guest_sdk_consumer', 'alloy_guest_media_consumer', 'alloy_guest_engine',
                   'alloy_guest_host')
        identity = prepare(out, evidence, targets, args.source_manifest, lock_fd=lock_fd)
        proof = run_probe(PACKAGE_PROBE, evidence, context, None)
        complete_receipt('package', identity, {'3': {PACKAGE_PROBE.name: proof}}, out, evidence,
                         args.source_manifest)
    else:
        targets = ('alloy_guest_engine', 'alloy_guest_media_consumer', 'alloy_guest_stream_consumer',
                   'alloy_guest_host')
        identity = prepare(out, evidence, targets, args.source_manifest, lock_fd=lock_fd)
        bundle = (args.bundle or evidence / 'bundle').resolve()
        if args.ark_results:
            require(args.bundle is not None, 'Import requires the original verified --bundle')
            rows = ark_rows(identity, bundle, args.ark_results.resolve(), evidence)
            complete_receipt('ark', identity, rows, out, evidence, args.source_manifest)
        else:
            manifest = evidence / 'manifest.json'
            run_logged([sys.executable, TOOLS / 'package_ark_media_test.py', '--destination', bundle,
                        '--out', out, '--acceptance-manifest', manifest, '--expected-hostname', host],
                       evidence / 'bundle.log')
            print('ARK_BUNDLE_READY_HARDWARE_PENDING', bundle, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument('--check', choices=('cpu', 'package', 'ark-bundle', 'assemble', 'sdk-examples'))
    action.add_argument('--write-source-manifest', type=Path)
    parser.add_argument('--out', type=Path)
    parser.add_argument('--evidence', type=Path)
    parser.add_argument('--source-manifest', type=Path)
    parser.add_argument('--alloy-data-dir', type=Path, default=TOOLS / 'testdata/alloy-data')
    parser.add_argument('--render-node', type=Path, default=Path('/dev/dri/renderD128'))
    parser.add_argument('--strace')
    parser.add_argument('--bundle', type=Path)
    parser.add_argument('--ark-results', type=Path, help='Returned results from the full Ark bundle run')
    for kind in ('cpu', 'pkg', 'ark'):
        parser.add_argument(f'--{kind}-evidence', type=Path)
    args = parser.parse_args()
    if args.write_source_manifest:
        target = args.write_source_manifest.resolve()
        require(not target.is_relative_to(REPO), 'Write the manifest outside the source checkout')
        save(target, git_source_manifest(REPO))
        return
    if not args.out or not args.evidence:
        parser.error('--check requires --out and --evidence')
    out, evidence = args.out.resolve(), args.evidence.resolve()
    validate_output(WORK, out, REPO)
    require(Path(os.environ['TMPDIR']).resolve() == temp_path(WORK) and evidence.is_relative_to(WORK),
            'Use the assigned guest workspace for TMPDIR and evidence')
    evidence.mkdir(parents=True)
    if args.check == 'sdk-examples':
        run_sdk_examples(out, evidence)
        return
    if args.check == 'assemble':
        inputs = (args.cpu_evidence, args.pkg_evidence, args.ark_evidence)
        require(all(inputs), 'Assembly requires --cpu-evidence, --pkg-evidence and --ark-evidence')
        paths = [directory.resolve() / 'receipt.json' for directory in inputs]
        result = assemble(*(read(path) for path in paths))
        require(source_identity(args.source_manifest) == result['identity']['source']
                and out.name == result['identity']['configuration']
                 and runtime_digests(out) == result['identity']['binaries'],
                'Current checkout/build differs from the assembled identity')
        result['receipt_sha256'] = dict(zip(STATUSES, map(digest, paths), strict=True))
        save(evidence / 'receipt.json', result)
        print(ACCEPTANCE_PASS, flush=True)
        return

    with runtime_lock(out) as lock_fd:
        run_runtime_check(args, out, evidence, lock_fd)


if __name__ == '__main__':
    try:
        main()
    except (ValueError, OSError, RuntimeError, subprocess.SubprocessError) as error:
        sys.exit(f'Guest acceptance failed: {error}')
