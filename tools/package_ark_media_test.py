#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Package the exact Release or explicitly requested Verify diagnostic outputs."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile

from guest_test_support.media.generate import generate
from guest_test_support.media.desktop_impact import PROBE
from ark_media_test import ACCEPTANCE_STREAM_CONSUMER, ACCEPTANCE_STREAM_SUPPORT, DIAGNOSTIC_BUNDLE, environment
from workspace import is_build_host, temp_path, validate_output


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def build_desktop_probe(source, destination):
    protocols = Path(subprocess.check_output(['pkg-config', '--variable=pkgdatadir', 'wayland-protocols'],
                                             text=True).strip())
    flags = shlex.split(subprocess.check_output(['pkg-config', '--cflags', '--libs', 'wayland-client'], text=True))
    with tempfile.TemporaryDirectory(prefix='desktop-protocols-') as scratch:
        build = Path(scratch)
        generated = []
        for name in ('presentation-time', 'xdg-shell'):
            xml = protocols / 'stable' / name / f'{name}.xml'
            subprocess.run(['wayland-scanner', 'client-header', xml, build / f'{name}-client.h'], check=True)
            code = build / f'{name}.c'
            subprocess.run(['wayland-scanner', 'private-code', xml, code], check=True)
            generated.append(code)
        subprocess.run(['cc', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', '-I', build,
                         '-o', destination, source, *generated, *flags], check=True)


def ark_fixture(destination, seconds=3620):
    # Use the tagged generator's separate cache key, not the old untagged media.
    return generate(destination, seconds, numbered_beeps=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--destination', type=Path, required=True)
    parser.add_argument('--verify-media-diagnostics', type=Path, metavar='SOURCE_RECEIPT',
                        help='Package the separate Verify diagnostic build, with its source receipt.')
    parser.add_argument('--expected-hostname', help='Require an exact hostname instead of build-guest admission')
    parser.add_argument('--out', type=Path)
    parser.add_argument('--acceptance-manifest', type=Path)
    args = parser.parse_args()
    repo = Path(__file__).resolve().parents[1]
    work = repo.parent
    assert is_build_host(args.expected_hostname), 'run only on the assigned host or an approved build guest'
    assert os.environ['TMPDIR'] == str(temp_path(work))
    if bool(args.out) != bool(args.acceptance_manifest) or args.out and args.verify_media_diagnostics:
        parser.error('Acceptance packaging requires both --out and --acceptance-manifest')
    diagnostic = args.verify_media_diagnostics is not None or bool(args.out and args.out.name == 'Verify_Alloy')
    configuration = 'Verify_Alloy' if diagnostic else 'Release_Alloy'
    out = args.out.resolve() if args.out else work / 'src/out' / configuration
    validate_output(work, out, repo)
    args_root = repo / 'tools/args'
    assert (out / 'args.gn').read_bytes() == (args_root / ('verify.gn' if diagnostic else 'release.gn')).read_bytes()
    if diagnostic:
        for name in ('release.gn', 'brave_static_args.gni'):
            assert (out.parent / 'alloy_args' / name).read_bytes() == (args_root / name).read_bytes(), name
    source_receipt = args.acceptance_manifest or args.verify_media_diagnostics
    if source_receipt:
        source_receipt = source_receipt.resolve(strict=True)
        assert source_receipt.is_relative_to(work / 'evidence')
    else:
        source_receipt = work / 'evidence/ark-release-final-source-01.json'
    acceptance = json.loads(source_receipt.read_text())['identity'] if args.acceptance_manifest else None
    destination = args.destination.absolute()
    assert destination.is_relative_to(work) and destination == destination.resolve()
    assert not destination.exists()
    destination.mkdir(parents=True)
    runtime = destination / 'runtime'
    runtime.mkdir()
    required = ['libcef.so', 'alloy_guest_host', 'alloy_guest_engine', 'alloy_guest_media_consumer']
    runtime_names = [*required, ACCEPTANCE_STREAM_CONSUMER] if acceptance else required
    files = {out / name for name in runtime_names}
    assert all(path.is_file() for path in files)
    libraries = {'libEGL.so', 'libGLESv2.so', 'libvk_swiftshader.so', 'libvulkan.so.1'}
    files.update(path for path in out.iterdir() if path.is_file() and (
        path.suffix in ('.pak', '.bin', '.dat') or path.name in libraries | {'vk_swiftshader_icd.json'}))
    assert (out / 'locales/en-US.pak').is_file()
    files.update(path for path in (out / 'locales').glob('en-US*.pak') if path.is_file())
    for path in sorted(files):
        target = runtime / path.relative_to(out)
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(path, target)
    if acceptance:
        assert acceptance['configuration'] == configuration
        assert acceptance['binaries'] == {name: digest(runtime / name) for name in required}
    tool_source = repo / 'tools/guest_test_support/media/desktop_impact_probe.c'
    build_desktop_probe(tool_source, runtime / PROBE)
    # Exercise the real app's CEF ABI/hash gate without starting a session.
    # sdk_consumer.cc returns 2 for an unknown argument, after its ABI check.
    link_root = destination.parent / (destination.name + '-link-check')
    link_root.mkdir(mode=0o700)
    link_env = environment(link_root, runtime, dict(audio_server='unix:/unused', sink=dict(name='alloy_app')))
    linked = subprocess.run([str(runtime / 'alloy_guest_media_consumer'), '--ark-bundle-link-check'],
        cwd=runtime, env=link_env, capture_output=True, text=True, timeout=30)
    assert linked.returncode == 2, (linked.returncode, linked.stdout, linked.stderr)
    link_receipt = (link_root / 'result.json' if diagnostic or acceptance else
                    work / 'evidence/ark-release-link-check-01.json')
    link_receipt.write_text(json.dumps(dict(returncode=linked.returncode, expected=2,
        scope=f'{configuration} app/library ABI and loader check only; no guest session or hardware test'), indent=2) + '\n')
    shutil.copy2(work / 'src/cef/LICENSE.txt', runtime / 'LICENSE.cef.txt')
    shutil.copy2(repo / 'LICENSE.md', runtime / 'LICENSE.alloy.md')
    for name in ('COPYING', 'COPYING.LESSER'):
        shutil.copy2(repo / name, runtime / name)
    fixtures = destination / 'fixtures'
    fixtures.mkdir()
    # Preserve monotone unique source IDs through the complete wall-time cap.
    source = ark_fixture(work / 'support/m4/ark-fixture')
    shutil.copy2(source, fixtures / 'source.mp4')
    shutil.copy2(source.with_suffix('.json'), fixtures / 'source.json')
    for name in ('player.html', 'interactive.html'):
        shutil.copy2(repo / 'tools/guest_test_support/media' / name, fixtures / name)
    support = destination / 'support'
    support.mkdir()
    shutil.copy2(repo / 'tools/ark_media_test.py', support / 'ark_media_test.py')
    shutil.copy2(repo / 'tools/run-guest-test', destination / 'run-guest-test')
    (destination / 'run-guest-test').chmod(0o755)
    for name in ('guest_test_support/__init__.py', 'guest_test_support/desktop_isolation.py',
                  'guest_test_support/session.py', 'guest_test_support/display.py', 'guest_test_support/certificate.py',
                  'guest_test_support/media/__init__.py',
                  'guest_test_support/media/analyze.py', 'guest_test_support/media/visibility.py',
                  'guest_test_support/media/coverage.py', 'guest_test_support/media/endpoints.py',
                  'guest_test_support/media/receipts.py',
                  'guest_test_support/media/desktop_impact.py',
                  'guest_test_support/media/mux_timing.py', 'guest_test_support/media/numbered_av.py'):
        target = support / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(repo / 'tools' / name, target)
    shutil.copy2(repo / 'tools/guest_test_support/media/guest-test-README.md', destination / 'README.md')
    inputs = {}
    for name in ('sdk_consumer.cc', 'reference_player.cc', 'reference_audio_device.h', 'reference_audio_rate.h',
                 'reference_timeline.h', 'reference_picture_admission.h', 'reference_window_geometry.h',
                 'reference_picture.cc', 'reference_picture.h', 'reference_video_pipe.h',
                 'reference_acquire_fence.h', 'reference_pixels.h', 'reference_readback_destination.h',
                 'reference_readback_order.h', 'reference_video_geometry.h',
                 'reference_player.h', 'reference_wayland.h', 'reference_wayland.cc', 'reference_mux.h',
                 'reference_receipts.h', 'reference_event_log.h',
                 'reference_input.h', 'reference_clipboard.cc', 'reference_clipboard.h'):
        inputs[name] = digest(repo / 'src/brave/alloy/guest/media' / name)
    inputs['alloy_input.h'] = digest(repo / 'src/cef/include/alloy/alloy_input.h')
    inputs['shared_input.cc'] = digest(repo / 'src/brave/alloy/guest/stream/shared_input.cc')
    inputs[tool_source.name] = digest(tool_source)
    metadata = dict(configuration=configuration, source_inputs=inputs,
        source_delivery_sha256=digest(source_receipt),
        args_gn=(out / 'args.gn').read_text(),
         runtime_sha256={name: digest(runtime / name) for name in [*runtime_names, PROBE]},
        desktop_impact=True,
        scope='User-run protected DMA-BUF when a render node is selected, otherwise protected shared memory; default ALSA audio',
        display_route='app-presenter-only existing Wayland session; headless guest',
        build_identity_sha256=digest(out / 'gen/brave/alloy/guest/build_identity.h'))
    if diagnostic:
        metadata['diagnostic_format'] = DIAGNOSTIC_BUNDLE
    if diagnostic or acceptance:
        shutil.copy2(source_receipt, support / 'source-delivery.json')
    if acceptance:
        metadata['acceptance_identity'] = acceptance
        runner = destination / 'run-guest-gpu-recovery'
        shutil.copy2(repo / 'tools/run-guest-gpu-recovery', runner)
        runner.chmod(0o755)
        shutil.copy2(repo / 'tools/guest_gpu_recovery_probe.py', support)
        for name in ACCEPTANCE_STREAM_SUPPORT:
            target = support / name
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(repo / 'tools' / name, target)
        for name in ('client.py', 'devices.py'):
            shutil.copy2(repo / 'tools/guest_test_support/media' / name,
                         support / 'guest_test_support/media' / name)
    (support / 'bundle.json').write_text(json.dumps(metadata, indent=2) + '\n')
    manifest = ''.join(digest(path) + '  ' + str(path.relative_to(destination)) + '\n'
        for path in sorted(destination.rglob('*')) if path.is_file())
    (destination / 'SHA256SUMS').write_text(manifest)
    subprocess.run(['sha256sum', '-c', 'SHA256SUMS'], cwd=destination, check=True)
    subprocess.run(['bash', '-n', str(destination / 'run-guest-test')], check=True)
    if acceptance:
        subprocess.run(['bash', '-n', str(destination / 'run-guest-gpu-recovery')], check=True)
    subprocess.run([str(destination / 'run-guest-test'), '--dry-run'], cwd=destination, check=True)
    print('ARK_MEDIA_BUNDLE_PACKAGED', destination, digest(destination / 'SHA256SUMS'), flush=True)


if __name__ == '__main__':
    main()
