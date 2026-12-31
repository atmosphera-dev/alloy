#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Assemble the redistributable Linux x64 SDK from Alloy's Release build."""
import argparse
import ast
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

from workspace import runtime_lock, validate_output, workspace_path

ALLOY_VERSION = '0.3.7-beta.1'
SDK_NAME = f'alloy-{ALLOY_VERSION}-linux-x64'
SDK_API_HASH = 'f38d3d987cdf119e9a46145f495b31474947842d'
SDK_HEADER_LISTS = {
    'cef_paths.gypi': ('autogen_cpp_includes', 'autogen_capi_includes'),
    'cef_paths2.gypi': ('includes_common', 'includes_common_capi', 'includes_capi',
                        'includes_wrapper', 'includes_linux', 'includes_linux_capi'),
}
SDK_BUILD_HEADERS = (
    'cef_api_versions.h', 'cef_color_ids.h', 'cef_command_ids.h', 'cef_config.h',
    'cef_pack_resources.h', 'cef_pack_strings.h', 'cef_version.h',
)
WRAPPER_LISTS = {
    'cef_paths.gypi': ('autogen_client_side',),
    'cef_paths2.gypi': ('libcef_dll_wrapper_sources_base', 'libcef_dll_wrapper_sources_common'),
}
EXCLUDED_CEF_HEADERS = (
    'cef_media_router', 'cef_component_updater', 'cef_server', 'cef_server_handler',
    'cef_command_handler', 'cef_urlrequest', 'cef_crash_util',
)
EXCLUDED_CEF_SYMBOLS = (
    'cef_launch_process', 'cef_urlrequest_create', 'cef_server_create',
    'cef_begin_tracing', 'cef_end_tracing', 'cef_media_router_get_global',
    'cef_crash_reporting_enabled', 'cef_set_crash_key_value',
    'cef_preference_manager_get_chrome_variations_as_switches',
    'cef_preference_manager_get_chrome_variations_as_strings',
)
RUNTIME_FILES = (
    'libcef.so', 'alloy_guest_host', 'alloy_guest_engine', 'libEGL.so', 'libGLESv2.so',
    'libvk_swiftshader.so', 'libvulkan.so.1', 'vk_swiftshader_icd.json',
)
SNAPSHOTS = ('v8_context_snapshot.bin', 'snapshot_blob.bin')
RESOURCE_FILES = (
    'chrome_100_percent.pak', 'chrome_200_percent.pak', 'resources.pak', 'icudtl.dat',
    'brave_100_percent.pak', 'brave_200_percent.pak', 'brave_resources.pak',
)


def copy_file(source, destination):
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(source, destination)


def cef_inventory(cef, lists, prefix):
    inventory = set()
    for manifest, keys in lists.items():
        variables = ast.literal_eval((cef / manifest).read_text())['variables']
        for key in keys:
            for value in variables[key]:
                path = Path(value)
                if not path.is_relative_to(prefix) or '..' in path.parts:
                    raise RuntimeError(f'Unexpected {manifest}:{key} entry: {value}')
                inventory.add(path)
    return sorted(inventory)


def forwarded_header(text):
    """The Chromium file that a CEF header only forwards to, or None. An SDK has no Chromium files."""
    code = [line.strip() for line in text.splitlines() if line.strip() and not line.startswith('//')]
    match = re.fullmatch(r'#include "(?!include/)([^"]+)"', code[0]) if len(code) == 1 else None
    return match and match[1]


def stage_sdk_headers(out, sdk):
    cef = out.parents[1] / 'cef'
    headers = set(cef_inventory(cef, SDK_HEADER_LISTS, 'include'))
    # The translator emits *_capi_versions.h alongside the installed C API;
    # those library-side variants are intentionally not public.
    for directory, pattern in (('include/alloy', '*.h'), ('include/capi/alloy', '*_capi.h')):
        public = {p.relative_to(cef) for p in (cef / directory).glob(pattern)}
        if not public or not public <= headers:
            raise RuntimeError(f'Missing or unlisted Alloy headers in {directory}: {public - headers}')
    headers.add(Path('include/internal/alloy_guest_navigation_types.h'))
    for path in sorted(headers):
        if 'test' not in path.parts:
            copy_file(cef / path, sdk / path)
    for name in SDK_BUILD_HEADERS:
        copy_file(out / 'gen/cef/include' / name, sdk / 'include' / name)
    # Same transfers as CEF's distribution, without a Chromium include. CEF's
    # lists do not name all of these files.
    for path in sorted((cef / 'include/base/internal').iterdir()):
        if source := forwarded_header(path.read_text()):
            copy_file(cef.parent / source, sdk / path.relative_to(cef))


def stage_wrapper(cef, sdk, template):
    wrapper = cef_inventory(cef, WRAPPER_LISTS, 'libcef_dll')
    for path in wrapper:
        copy_file(cef / path, sdk / path)
    # The full CEF wrapper defines test helper functions. Its private include
    # path satisfies those sources without adding test interfaces to include/.
    for path in cef_inventory(cef, SDK_HEADER_LISTS, 'include'):
        if 'test' in path.parts:
            copy_file(cef / path, sdk / 'libcef_dll/private' / path)
    sources = '\n'.join(f'  "{path.as_posix()}"' for path in wrapper if path.suffix == '.cc')
    (sdk / 'CMakeLists.txt').write_text(
        template.read_text().replace('@ALLOY_WRAPPER_SOURCES@', sources), encoding='ascii')


def stage_runtime(out, sdk):
    lib = sdk / 'lib'
    resources = sdk / 'Resources'
    snapshots = [name for name in SNAPSHOTS if (out / name).is_file()]
    if not snapshots:
        raise RuntimeError(f'No V8 snapshot in {out}')
    for name in (*RUNTIME_FILES, *snapshots):
        copy_file(out / name, lib / name)
    copy_file(out / 'chrome_sandbox', lib / 'chrome-sandbox')
    locales = sorted((out / 'locales').glob('*.pak'))
    if not (out / 'locales/en-US.pak').is_file():
        raise RuntimeError(f'Missing en-US locale in {out}')
    for path in locales:
        copy_file(path, resources / 'locales' / path.name)
    for name in RESOURCE_FILES:
        copy_file(out / name, resources / name)
    # CEF and the guest engine resolve these resources next to the executable.
    # Keep a single copy under Resources, with relocatable sibling links.
    for name in (*RESOURCE_FILES, 'locales'):
        (lib / name).symlink_to(Path('../Resources') / name, target_is_directory=name == 'locales')


def sdk_version(include, pins):
    header = (include / 'cef_version.h').read_text()
    macros = dict(re.findall(r'^#define (CEF_VERSION|CEF_COMMIT_HASH) "([^"]+)"$', header, re.M))
    if not macros.get('CEF_VERSION') or macros.get('CEF_COMMIT_HASH') != pins['cef']['revision']:
        raise RuntimeError('Generated CEF version or commit does not match the composed SDK')
    api_header = (include / 'cef_api_versions.h').read_text()
    linux_hash = re.search(r'^#(?:el)?if defined\(OS_LINUX\)\n'
                           r'#define CEF_API_HASH_999999 "([0-9a-f]{40})"$', api_header, re.M)
    if not linux_hash or linux_hash[1] != SDK_API_HASH:
        raise RuntimeError('Generated Linux experimental API hash does not match the SDK pin')
    return dict(alloy=ALLOY_VERSION, chromium=pins['chromium']['tag'],
                cef_version=macros['CEF_VERSION'], cef_commit=macros['CEF_COMMIT_HASH'],
                cef_branch=pins['cef']['branch'], brave=pins['brave-core']['version'],
                linux_x64_experimental_api_hash=linux_hash[1])


def stage_notices(repo, src, licenses):
    for source, name in (
        (repo / 'LICENSE.md', 'Alloy-LICENSE.md'),
        (repo / 'COPYING', 'COPYING'),
        (repo / 'COPYING.LESSER', 'COPYING.LESSER'),
        (src / 'LICENSE', 'Chromium-LICENSE'),
        (src / 'brave/LICENSE', 'Brave-LICENSE'),
        (src / 'brave/LICENSE.html', 'Brave-LICENSE.html'),
        (src / 'cef/LICENSE.txt', 'CEF-LICENSE.txt'),
    ):
        copy_file(source, licenses / name)
    # Generate the real notice inventory; non-official Chromium builds can
    # contain only the sample about:credits page in their resource packs.
    env = dict(os.environ, PYTHONPATH=str(src / 'brave/script'))
    subprocess.run([
        'python3', 'tools/licenses/licenses.py', 'credits', '--target-os', 'linux',
        licenses / 'Chromium-CREDITS.html',
    ], cwd=src, env=env, check=True)


def check_staged_paths(sdk):
    excluded = {stem + suffix for stem in EXCLUDED_CEF_HEADERS
                for suffix in ('.h', '_capi.h', '_capi_versions.h',
                               '_cpptoc.h', '_cpptoc.cc', '_ctocpp.h', '_ctocpp.cc')}
    runtime_names = {*RUNTIME_FILES, *SNAPSHOTS, 'chrome-sandbox'}
    aliases = {Path('lib') / name: Path('../Resources') / name
               for name in (*RESOURCE_FILES, 'locales')}
    for path in sdk.rglob('*'):
        relative = path.relative_to(sdk)
        invalid = (bool({'tests', 'testdata', 'tools'} & set(relative.parts))
                   or relative.parts[0] == 'include' and 'test' in relative.parts
                   or path.name in excluded
                   or bool(re.search(r'(^|[_-])(verify|unittests?|probe)([_\-.]|$)', path.name, re.I))
                   or path.name in {'cefclient', 'cefsimple', 'ceftests'})
        if path.is_symlink():
            invalid |= relative not in aliases or path.readlink() != aliases.get(relative) or not path.exists()
        elif path.is_file():
            # Only the enumerated Release runtime files may be in lib/ or executable.
            runtime_file = relative == Path('lib') / path.name and path.name in runtime_names
            if not runtime_file:
                with path.open('rb') as stream:
                    elf = stream.read(4) == b'\x7fELF'
                invalid |= relative.parts[0] == 'lib' or bool(path.stat().st_mode & 0o111) or elf
        elif not path.is_dir():
            invalid = True
        if invalid:
            raise RuntimeError(f'Unexpected staged SDK content: {relative}')


def check_exports(lib):
    output = subprocess.check_output(['nm', '-D', '--defined-only', '--format=posix', lib], text=True)
    exports = {line.split()[0].split('@', 1)[0] for line in output.splitlines() if line.strip()}
    if 'cef_api_hash' not in exports:
        raise RuntimeError(f'Missing cef_api_hash export from {lib}')
    if leaked := exports.intersection(EXCLUDED_CEF_SYMBOLS):
        raise RuntimeError(f'Excluded SDK exports: {", ".join(sorted(leaked))}')


def write_archive(sdk, archive):
    checksum = archive.with_suffix('.zst.sha256')
    if os.path.lexists(archive) or os.path.lexists(checksum):
        raise FileExistsError(f'Refusing to overwrite {archive} or its checksum')
    with tempfile.TemporaryDirectory(prefix='.archive-', dir=archive.parent) as directory:
        payload = Path(directory) / archive.name
        subprocess.run([
            'tar', '--sort=name', '--owner=0', '--group=0', '--numeric-owner',
            '-I', 'zstd -T0', '-cf', payload, '-C', sdk.parent, sdk.name,
        ], check=True)
        with payload.open('rb') as stream:
            digest = hashlib.file_digest(stream, 'sha256').hexdigest()
        sidecar = Path(directory) / checksum.name
        sidecar.write_text(f'{digest}  {archive.name}\n', encoding='ascii')
        os.link(sidecar, checksum)
        try:
            os.link(payload, archive)
        except OSError:
            checksum.unlink()
            raise


def package(repo, out, destination):
    src = out.parents[1]
    assets = repo / 'tools/sdk_linux'
    pins = json.loads((repo / 'pins.json').read_text())
    if (out / 'args.gn').read_bytes() != (repo / 'tools/args/release.gn').read_bytes():
        raise RuntimeError(f'Expected committed Release configuration in {out}')
    tree = destination / SDK_NAME
    archive = destination / (SDK_NAME + '.tar.zst')
    fd = os.open(destination, os.O_RDONLY | os.O_DIRECTORY)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        if os.path.lexists(tree):
            raise FileExistsError(f'Refusing to overwrite {tree}')
        with tempfile.TemporaryDirectory(prefix='.sdk-', dir=destination) as directory:
            sdk = Path(directory) / SDK_NAME
            stage_sdk_headers(out, sdk)
            stage_wrapper(src / 'cef', sdk, assets / 'CMakeLists.txt.in')
            stage_runtime(out, sdk)
            stage_notices(repo, src, sdk / 'LICENSES')
            copy_file(assets / 'README.md', sdk / 'README.md')
            copy_file(repo / 'packaging/linux/alloy-guest.apparmor.in',
                      sdk / 'packaging/alloy-guest.apparmor.in')
            version = sdk_version(sdk / 'include', pins)
            (sdk / 'VERSION.json').write_text(json.dumps(version, indent=2) + '\n', encoding='ascii')
            check_staged_paths(sdk)
            check_exports(sdk / 'lib/libcef.so')
            sdk.rename(tree)
            try:
                write_archive(tree, archive)
            except BaseException:
                tree.rename(sdk)
                raise
    finally:
        os.close(fd)
    return archive


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--destination', required=True, type=Path,
                        help='Directory for the SDK tree, archive and SHA-256 sidecar')
    args = parser.parse_args()
    repo = Path(__file__).resolve().parents[1]
    work = workspace_path(repo)
    out = work / 'src/out/Release_Alloy'
    destination = args.destination.resolve()
    try:
        validate_output(work, out, repo)
        if not destination.is_relative_to(work.parent) or destination in (work.parent, work, out):
            raise RuntimeError('The SDK destination must be in the assigned disk-backed workspace')
        destination.mkdir(parents=True, exist_ok=True)
        with runtime_lock(out):
            archive = package(repo, out, destination)
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        parser.exit(1, f'{parser.prog}: {error}\n')
    print(f'ALLOY_SDK_PACKAGED {archive}')


if __name__ == '__main__':
    main()
