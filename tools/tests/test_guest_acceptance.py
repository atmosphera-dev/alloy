# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import copy
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import guest_acceptance as acceptance
import guest_desktop_probe as desktop
import guest_gpu_recovery_probe as hardware_probe
import guest_stream_probe as stream
import workspace


class DesktopHostAdmissionTest(unittest.TestCase):
    def test_desktop_probe_admits_only_provisioned_build_hosts(self):
        marker = SimpleNamespace(st_uid=0, st_mode=stat.S_IFREG | 0o644)
        argv = ['guest_desktop_probe.py', '--out', '/output', '--evidence', '/evidence', '--cpu']
        for hostname, provisioned in (('alloy-gm-m9', True), ('alloy-gm-m9', False),
                                      ('laptop', False), ('ark', False)):
            with self.subTest(hostname=hostname, provisioned=provisioned), \
                 patch.object(workspace.socket, 'gethostname', return_value=hostname), \
                 patch.object(Path, 'lstat', side_effect=None if provisioned else FileNotFoundError,
                              return_value=marker), \
                 patch.object(sys, 'argv', argv), patch.object(Path, 'resolve', lambda path: path), \
                 patch.object(desktop, 'probe') as probe:
                if provisioned:
                    desktop.main()
                    probe.assert_called_once_with(Path('/output'), Path('/evidence'), None, False)
                else:
                    with self.assertRaises(AssertionError):
                        desktop.main()
                    probe.assert_not_called()


class AssemblyTest(unittest.TestCase):
    def setUp(self):
        self.identity = dict(
            source=dict(commit='a' * 40, tree='b' * 40, sha256='c' * 64, dirty=False),
            configuration='Verify_Alloy',
            apply_fingerprint='d' * 64,
            cef_api_hash=acceptance.SDK_API_HASH,
            binaries={name: 'f' * 64 for name in acceptance.RUNTIME_BINARIES},
        )
        self.cpu = self.receipt('cpu', acceptance.CPU_COMPLETE)
        self.cpu['sdk_examples'] = dict(status='pass', markers=[acceptance.SDK_PASS],
                                        cef_api_hash=acceptance.SDK_API_HASH, evidence_sha256='e' * 64)
        self.package = self.receipt('package', acceptance.PACKAGE_PASS)
        self.ark = self.receipt('ark', acceptance.ARK_PASS)

    def receipt(self, kind, status):
        rows = {
            str(number): {
                name: dict(status='pass', markers=list(markers), evidence_sha256='a' * 64)
                for name, markers in checks.items()
            }
            for number, checks in acceptance.REQUIRED[kind].items()
        }
        return dict(schema=1, kind=kind, identity=copy.deepcopy(self.identity), status=status, rows=rows)

    def test_complete_receipts_pass(self):
        result = acceptance.assemble(self.cpu, self.package, self.ark)
        self.assertEqual(result['status'], acceptance.ACCEPTANCE_PASS)
        self.assertEqual(result['sdk_examples'], self.cpu['sdk_examples'])

    def test_cpu_requires_matching_sdk_examples(self):
        for sdk in ({}, {**self.cpu['sdk_examples'], 'cef_api_hash': '0' * 40}):
            with self.subTest(sdk=sdk), self.assertRaisesRegex(ValueError, 'SDK example evidence'):
                acceptance.assemble(dict(self.cpu, sdk_examples=sdk), self.package, self.ark)

    def test_missing_row_fails(self):
        del self.cpu['rows']['10']
        with self.assertRaisesRegex(ValueError, 'row'):
            acceptance.assemble(self.cpu, self.package, self.ark)

    def test_skipped_required_check_fails(self):
        self.cpu['rows']['10']['recording']['status'] = 'skipped'
        with self.assertRaisesRegex(ValueError, 'recording'):
            acceptance.assemble(self.cpu, self.package, self.ark)

    def test_ark_or_package_binary_mismatch_fails(self):
        for label, receipt in [('ark', self.ark), ('package', self.package)]:
            with self.subTest(receipt=label):
                changed = copy.deepcopy(receipt)
                changed['identity']['binaries']['libcef.so'] = '0' * 64
                package, ark = (changed, self.ark) if label == 'package' else (self.package, changed)
                with self.assertRaisesRegex(ValueError, 'identity'):
                    acceptance.assemble(self.cpu, package, ark)

    def test_source_mismatch_fails(self):
        self.ark['identity']['source']['tree'] = '0' * 40
        with self.assertRaisesRegex(ValueError, 'identity'):
            acceptance.assemble(self.cpu, self.package, self.ark)

    def test_missing_orca_outcome_fails(self):
        self.cpu['rows']['9']['accessibility']['markers'].remove('GUEST_ORCA_PASS')
        with self.assertRaisesRegex(ValueError, 'GUEST_ORCA_PASS'):
            acceptance.assemble(self.cpu, self.package, self.ark)

    def test_missing_gpu_recovery_or_exhaustion_fails(self):
        for name in ('gpu-recovery', 'gpu-exhaustion'):
            with self.subTest(probe=name):
                ark = copy.deepcopy(self.ark)
                ark['rows'].get('4', {}).pop(name, None)
                with self.assertRaisesRegex(ValueError, 'gpu-'):
                    acceptance.assemble(self.cpu, self.package, ark)

    def test_failed_gpu_recovery_or_exhaustion_fails(self):
        for name in ('gpu-recovery', 'gpu-exhaustion'):
            with self.subTest(probe=name):
                ark = copy.deepcopy(self.ark)
                actual = ark['rows'].setdefault('4', {}).setdefault(name, {})
                actual['status'] = 'failed'
                with self.assertRaisesRegex(ValueError, name):
                    acceptance.assemble(self.cpu, self.package, ark)

    def test_gpu_stream_cases_are_required_only_in_hardware_receipt(self):
        for name in ('stream-recovery-overlap', 'stream-held-touch-picture-kind'):
            with self.subTest(probe=name):
                self.assertNotIn(name, self.cpu['rows']['6'])
                for failed in (False, True):
                    with self.subTest(failed=failed):
                        ark = copy.deepcopy(self.ark)
                        if failed:
                            ark['rows']['6'][name]['status'] = 'failed'
                        else:
                            del ark['rows']['6'][name]
                        with self.assertRaisesRegex(ValueError, name):
                            acceptance.assemble(self.cpu, self.package, ark)


class SdkExampleTest(unittest.TestCase):
    def test_example_must_report_exactly_one_pinned_hash(self):
        expected = f'SDK_EXAMPLE_PASS {acceptance.SDK_API_HASH}\n'
        self.assertEqual(acceptance.sdk_example_hash(expected, Path('run.log')),
                         acceptance.SDK_API_HASH)
        for text in ('', 'SDK_EXAMPLE_PASS ' + '0' * 40, expected * 2):
            with self.subTest(text=text), self.assertRaisesRegex(ValueError, 'Expected SDK API hash'):
                acceptance.sdk_example_hash(text, Path('run.log'))

    def test_compiler_dependencies_must_stay_inside_public_sdk(self):
        with tempfile.TemporaryDirectory() as directory:
            sdk = Path(directory).resolve()
            source = sdk / 'example.c'
            depfile = sdk / 'example.d'
            public = 'include/capi/alloy/alloy_guest_session_capi.h'
            depfile.write_text(f'example.o: example.c \\\n {public}\n')
            acceptance.validate_sdk_dependencies(depfile, source, sdk, sdk)
            depfile.write_text(f'example.o: example.c {public} include/../private.h\n')
            with self.assertRaisesRegex(ValueError, 'Private SDK includes.*private.h'):
                acceptance.validate_sdk_dependencies(depfile, source, sdk, sdk)


class RuntimeGateTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.work = Path(temporary.name)
        self.out = self.work / 'src/out/Verify_Alloy'
        self.out.mkdir(parents=True)
        self.evidence = self.work / 'evidence'
        for name in acceptance.RUNTIME_BINARIES:
            (self.out / name).write_text(name)
        self.identity = dict(source={'commit': 'test'}, configuration=self.out.name,
                             binaries={name: acceptance.digest(self.out / name)
                                       for name in acceptance.RUNTIME_BINARIES})

    def gate(self, check, prepare, probe, *, cpu_rows=None, save=None):
        argv = ['guest_acceptance.py', '--check', check, '--out', str(self.out),
                '--evidence', str(self.evidence)]
        with patch.object(sys, 'argv', argv), patch.dict(os.environ, TMPDIR=str(self.work)), \
             patch.object(acceptance, 'WORK', self.work), patch.object(acceptance, 'validate_output'), \
             patch.object(acceptance, 'temp_path', return_value=self.work), \
             patch.object(acceptance, 'source_identity', return_value=self.identity['source']), \
             patch.object(acceptance, 'validate_receipt'), \
             patch.object(acceptance, 'run_sdk_examples', return_value={}), \
             patch.object(acceptance, 'check_reference_programs'), \
             patch.object(acceptance, 'cpu_rows', side_effect=cpu_rows), \
             patch.object(acceptance, 'run_probe', side_effect=probe), \
             patch.object(acceptance, 'run_logged'), \
             patch.object(acceptance, 'prepare', side_effect=prepare) as setup, \
             patch.object(acceptance, 'save', side_effect=save or acceptance.save):
            acceptance.main()
        return setup.call_args.args[2]

    def assert_runtime_locked(self):
        with (self.out / '.alloy-runtime.lock').open('a') as lock:
            with self.assertRaises(BlockingIOError):
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)

    def test_package_holds_runtime_lock_through_publication(self):
        def prepare(*args, **kwargs):
            self.assert_runtime_locked()
            return self.identity

        def probe(*args):
            self.assert_runtime_locked()
            return {'status': 'pass'}

        def save(path, value):
            self.assert_runtime_locked()
            acceptance_save(path, value)

        acceptance_save = acceptance.save
        self.gate('package', prepare, probe, save=save)
        self.assertTrue((self.evidence / 'receipt.json').is_file())
        with (self.out / '.alloy-runtime.lock').open('a') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)

    def test_digest_changed_during_probes_blocks_receipt(self):
        for check in ('cpu', 'package'):
            with self.subTest(check=check):
                self.evidence = self.work / check
                runtime = self.out / 'alloy_guest_engine'
                runtime.write_text(runtime.name)

                def probe(*args):
                    runtime.write_text('replacement')
                    return {}

                with self.assertRaisesRegex(ValueError, 'Runtime.*alloy_guest_engine'):
                    self.gate(check, lambda *args, **kwargs: self.identity, probe, cpu_rows=probe)
                self.assertFalse((self.evidence / 'receipt.json').exists())

    def test_package_and_ark_build_host_before_runtime_hashing(self):
        for check in ('package', 'ark-bundle'):
            with self.subTest(check=check):
                self.evidence = self.work / check
                targets = self.gate(check, lambda *args, **kwargs: self.identity, lambda *args: {})
                self.assertIn('alloy_guest_host', targets)


class ProducerReceiptTest(unittest.TestCase):
    memory = (
        'memory-navigation-and-sharing', 'memory-independent-context-isolation',
        'memory-and-stateless-mixed-contexts', 'memory-reference-outlives-all-browsers',
        'memory-native-context-retirement', 'memory-gone-after-native-retirement',
        'memory-context-http-cache', 'memory-context-no-added-paths',
    )
    stateless = (
        'default-file-api-disabled', 'storage-admission', 'document-permission-grant',
        'same-document-network', 'cross-document-network', 'document-permission-boundary',
        'document-view-zoom', 'document-media-identity', 'document-noise-identity',
        'url-only-back-forward', 'expired-permission-callback', 'tls-session-boundary',
        'tab-close-stack', 'osr-datalist-parity', 'native-history-flags',
        'http-cache-refetched', 'no-files-beyond-baseline',
    )

    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.work = Path(temporary.name)
        self.evidence = self.work / 'evidence'
        self.evidence.mkdir()
        self.out = self.work / 'src/out/Verify_Alloy'

    def run_probe(self, name, lines):
        probe = next(probe for probe in acceptance.PROBES if probe.name == name)

        def log(_command, target, _env):
            text = '\n'.join(lines) + '\n'
            target.write_text(text)
            return text

        with patch.object(acceptance, 'WORK', self.work), patch.object(acceptance, 'run_logged', log):
            return acceptance.run_probe(probe, self.evidence, {'out': self.out}, {})

    def profile(self, name, modes, *, result_ok=True, omit_marker=None):
        root = self.evidence / f'{name}-Verify_Alloy-123'
        root.mkdir(exist_ok=True)
        (root / 'result.json').write_text(json.dumps(dict(
            pass_=result_ok, config=self.out.name,
            results=[dict(mode=mode, checks=checks, normal_shutdown=True)
                     for mode, checks in modes.items()],
        )))
        markers = [f'PASS {check}' + ('' if mode == 'memory' else f' {mode}')
                   for mode, checks in modes.items() for check in checks]
        return self.run_probe(name, [f'PROFILE_EVIDENCE {root}', *(
            marker for marker in markers if marker != omit_marker)])

    def test_memory_requires_named_checks_and_passing_result(self):
        modes = {'memory': self.memory}
        self.assertEqual(self.profile('profile-memory', modes)['status'], 'pass')
        for check in self.memory:
            with self.subTest(check=check):
                with self.assertRaisesRegex(ValueError, check):
                    self.profile('profile-memory', modes, omit_marker=f'PASS {check}')
        with self.assertRaisesRegex(ValueError, 'profile-memory.*result'):
            self.profile('profile-memory', modes, result_ok=False)

    def test_stateless_requires_every_check_in_both_modes(self):
        modes = dict(keep=self.stateless, cut=self.stateless)
        self.assertEqual(self.profile('profile-stateless', modes)['status'], 'pass')
        for mode in modes:
            with self.subTest(mode=mode):
                with self.assertRaisesRegex(ValueError, mode):
                    self.profile('profile-stateless', {key: checks for key, checks in modes.items() if key != mode})
        with self.assertRaisesRegex(ValueError, 'storage-admission cut'):
            self.profile('profile-stateless', modes, omit_marker='PASS storage-admission cut')

    def test_cpu_video_selects_the_local_fixture(self):
        probe = next(probe for probe in acceptance.PROBES if probe.name == 'media-video')
        self.assertEqual(probe.args[-2:], ('--source', 'local'))

    def test_cpu_video_requires_availability_and_all_three_consumers(self):
        case = self.evidence / 'media-video'
        case.mkdir()
        result = dict(available=True, delivered_unique=7, presented_unique=5, recorded_unique=4)
        path = case / 'result.json'
        path.write_text(json.dumps(result))
        self.assertEqual(self.run_probe('media-video', ['GUEST_CPU_VIDEO_DATA {}'])['status'], 'pass')
        for field in result:
            with self.subTest(field=field):
                path.write_text(json.dumps({**result, field: False if field == 'available' else 0}))
                with self.assertRaisesRegex(ValueError, 'did not observe playback'):
                    self.run_probe('media-video', ['GUEST_CPU_VIDEO_DATA {}'])

    def test_stream_input_selection_runs_matrix_before_marker(self):
        evidence = self.evidence / 'stream-input'
        with patch.object(stream, 'WORK', self.work), patch.object(stream, 'validate_output'), \
             patch.object(stream.http.server, 'HTTPServer'), patch.object(stream, 'input_checks') as input_checks, \
             patch('builtins.print') as print_log:
            def observe_marker(marker, **_kwargs):
                self.assertEqual(marker, 'GUEST_STREAM_PASS')
                input_checks.assert_called_once()

            input_checks.return_value = [{'case': 'input-matrix-case', 'status': 'passed'}]
            print_log.side_effect = observe_marker
            stream.main(['--out', str(self.out), '--evidence', str(evidence), '--check', 'input'])
        result = json.loads((evidence / 'result.json').read_text())
        self.assertEqual(result['cases'], input_checks.return_value)
        self.assertEqual(result['status'], 'passed')

    def test_ark_stream_receipts_are_bound_to_the_hardware_bundle_and_case(self):
        bundle = self.work / 'bundle'
        results = self.work / 'ark-results'
        results.mkdir()
        identity = {'tree': 'staged tree'}
        gpu = dict(node='/dev/dri/renderD129', pci_id='8086:e212', driver='xe')
        summary = {'bundle_sha256': 'a' * 64}

        def run(out, case, check, node):
            self.assertEqual(out, bundle / 'runtime')
            self.assertEqual(node, gpu['node'])
            case.mkdir()
            result = dict(check=check, status='passed', cases=[dict(case=check, status='passed')])
            (case / 'result.json').write_text(json.dumps(result))

        with patch.object(hardware_probe, 'run_stream_probe', side_effect=run) as run_probe, \
             patch('builtins.print'):
            hardware_probe.observe_stream_recovery(bundle, results, gpu, identity, summary['bundle_sha256'])
        self.assertEqual(run_probe.call_count, 2)
        for name in ('stream-recovery-overlap', 'stream-held-touch-picture-kind'):
            with self.subTest(probe=name):
                source = results / name
                proof = acceptance.stream_run_proof(name, source, self.evidence, identity, summary, gpu)
                self.assertEqual(proof['markers'], ['GUEST_STREAM_PASS'])
                with self.assertRaisesRegex(ValueError, name):
                    acceptance.stream_run_proof(name, source, self.evidence, identity,
                                                dict(bundle_sha256='b' * 64), gpu)
                result = source / 'result.json'
                result.write_text(json.dumps(dict(check='frames', status='passed', cases=[])))
                receipt = source / 'receipt.json'
                receipt.write_text(json.dumps({**json.loads(receipt.read_text()),
                                               'result_sha256': acceptance.digest(result)}))
                with self.assertRaisesRegex(ValueError, 'required passing stream case'):
                    acceptance.stream_run_proof(name, source, self.evidence, identity, summary, gpu)


class EverythingIsBuiltTest(unittest.TestCase):
    # Built by the list of the release round, which is kept outside of this repository.
    RELEASE_ROUND = {
        'alloy_app_network_boundary_unittests', 'alloy_app_network_unittests', 'alloy_browser_creation_consumer',
        'alloy_embedded_profile_consumer', 'alloy_encrypted_adblock_consumer', 'alloy_encrypted_ssl_consumer',
        'alloy_guard_boundary_unittests', 'alloy_profile_auto_lock_consumer', 'alloy_reference_audio_quantization',
        'alloy_status_boundary_unittests', 'alloy_status_unittests', 'alloy_windowed_retirement_consumer',
    }

    def test_no_program_of_ours_is_missing_in_every_list(self):
        targets = set()
        for path in (acceptance.REPO / 'src/brave/alloy').rglob('BUILD.gn'):
            targets |= set(re.findall(r'^ *(?:test|executable)\("([^"]+)"\)', path.read_text(), re.M))
        self.assertIn('alloy_regular_input_probe', targets)
        self.assertEqual(targets - set(acceptance.BUILD_TARGETS), self.RELEASE_ROUND)

    def test_a_program_that_does_not_compile_is_named_after_all_were_tried(self):
        with tempfile.TemporaryDirectory() as directory:
            evidence, tried = Path(directory), []

            def check(source, out, log):
                tried.append(source)
                return source.name != 'reference_wayland_probe.cc'

            with patch.object(acceptance, 'check_program', check), \
                    self.assertRaisesRegex(ValueError, 'no longer compile: reference_wayland_probe.cc;'):
                acceptance.check_reference_programs(evidence, evidence)
        self.assertEqual(tuple(tried), acceptance.REFERENCE_PROGRAMS)
        self.assertIn('reference-hidden.cc', {path.name for path in tried})


class SourceManifestTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name) / 'repo'
        self.root.mkdir()
        self.tracked = self.root / 'tools' / 'fixture.py'
        self.tracked.parent.mkdir()
        original = b'pass\n'
        self.tracked.write_bytes(original)
        self.manifest = dict(
            schema=1, commit='a' * 40, tree='b' * 40, dirty=False,
            files={'tools/fixture.py': dict(sha256=hashlib.sha256(original).hexdigest(), mode='100644')},
        )

    def test_exact_delivery_passes(self):
        identity = acceptance.verify_source_manifest(self.root, self.manifest)
        self.assertEqual(identity['commit'], self.manifest['commit'])
        self.assertEqual(identity['tree'], self.manifest['tree'])

    def test_modified_file_is_rejected(self):
        self.tracked.write_bytes(b'changed\n')
        with self.assertRaisesRegex(ValueError, 'modified.*tools/fixture.py'):
            acceptance.verify_source_manifest(self.root, self.manifest)

    def test_missing_file_is_rejected(self):
        self.tracked.unlink()
        with self.assertRaisesRegex(ValueError, 'missing.*tools/fixture.py'):
            acceptance.verify_source_manifest(self.root, self.manifest)

    def test_unexpected_hidden_file_is_rejected(self):
        (self.tracked.parent / '.unexpected').touch()
        with self.assertRaisesRegex(ValueError, r'unexpected.*tools/\.unexpected'):
            acceptance.verify_source_manifest(self.root, self.manifest)

    def test_mode_change_is_rejected(self):
        self.tracked.chmod(0o755)
        with self.assertRaisesRegex(ValueError, 'modified.*tools/fixture.py'):
            acceptance.verify_source_manifest(self.root, self.manifest)


class UnitSummaryTest(unittest.TestCase):
    def test_chromium_launcher_requires_all_enabled_tests_to_pass_once(self):
        summary = dict(all_tests=['Suite.First', 'Suite.Second', 'Suite.DISABLED_Third'],
                       disabled_tests=['Suite.DISABLED_Third'],
                       per_iteration_data=[{'Suite.First': [{'status': 'SUCCESS'}],
                                            'Suite.Second': [{'status': 'SUCCESS'}]}])
        acceptance.validate_unit_summary(summary, Path('test.json'))
        summary['per_iteration_data'][0]['Suite.Second'] = [{'status': 'SKIPPED'}]
        with self.assertRaisesRegex(ValueError, 'Suite.Second'):
            acceptance.validate_unit_summary(summary, Path('test.json'))
        del summary['per_iteration_data'][0]['Suite.Second']
        with self.assertRaisesRegex(ValueError, 'Suite.Second'):
            acceptance.validate_unit_summary(summary, Path('test.json'))


if __name__ == '__main__':
    unittest.main()
