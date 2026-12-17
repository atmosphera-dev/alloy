# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Lock-driver receipts must reject missing paths and weaker protection."""
import errno
import json
import os
from pathlib import Path
import pwd
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from guest_lock_probe import (bus_calls, correlate_render_grant, inventory, inventory_equal, main, protected,
                              render_grant_launch, role_of, verify_render_grant, wait_bus_output)


class LockDeviceFixture(unittest.TestCase):
    @unittest.skipUnless(os.environ.get('ALLOY_LOCK_UNITTEST_BINARY'), 'requires the native lock test binary')
    def test_wrapper_provisions_drm_without_changing_the_outer_dev(self):
        wrapper = Path(__file__).resolve().parents[1] / 'run_guest_lock_unittests.sh'
        binary = Path(os.environ['ALLOY_LOCK_UNITTEST_BINARY']).resolve(strict=True)
        with tempfile.TemporaryDirectory(dir=os.environ['TMPDIR']) as directory:
            result = subprocess.run([
                'sudo', '-n', 'unshare', '--mount', '--propagation', 'private', 'bash', '-euc', r'''
                    mount -t tmpfs -o mode=0755 tmpfs "$1"
                    cp -a /dev/{null,zero,full,random,urandom,tty} "$1/"
                    mkdir "$1/shm"
                    mount --bind /dev/shm "$1/shm"
                    mount --move "$1" /dev
                    [[ ! -e /dev/dri && ! -L /dev/dri ]]
                    echo "Outer /dev/dri absent before wrapper"
                    status=0
                    runuser --preserve-environment -u "$2" -- env TMPDIR="$3" \
                        bash "$4" "$5" || status=$?
                    [[ ! -e /dev/dri && ! -L /dev/dri ]]
                    echo "Outer /dev/dri absent after wrapper"
                    exit "$status"
                ''', 'bash', directory, pwd.getpwuid(os.getuid()).pw_name, os.environ['TMPDIR'], wrapper, binary,
            ], capture_output=True, text=True, timeout=120)
        output = result.stdout + result.stderr
        self.assertIn('Outer /dev/dri absent before wrapper', output)
        self.assertIn('Outer /dev/dri absent after wrapper', output)
        self.assertEqual(result.returncode, 0, output)
        for test in ('RenderGrantRejectsNonRenderPathsAndDeviceAliases',
                     'SelectedRenderGrantDoesNotAuthorizeOtherNodesOrDiskWrites'):
            self.assertRegex(output, rf'\[(?: +OK +|\d+/\d+)\] LinuxLockTest\.{test} \(\d+ ms\)')


class LockReceipts(unittest.TestCase):
    def test_render_grant_requires_the_fixture_wrapper_and_named_test(self):
        with tempfile.TemporaryDirectory() as directory, patch('guest_lock_probe.run') as runner:
            root = Path(directory)
            out = root / 'out'
            self.assertEqual(verify_render_grant(out, root)['status'], 'passed')
            command = runner.call_args.args[0]
            self.assertEqual(command[0], 'bash')
            self.assertEqual(command[1].name, 'run_guest_lock_unittests.sh')
            self.assertEqual(command[2], out / 'alloy_guest_lock_unittests')
            self.assertEqual(command[3], '--launch')
            self.assertIn('--gtest_filter=LinuxLockTest.SelectedRenderGrantDoesNotAuthorizeOtherNodesOrDiskWrites', command)
            runner.side_effect = subprocess.CalledProcessError(1, command)
            with self.assertRaises(subprocess.CalledProcessError):
                verify_render_grant(out, root)

    def test_report_must_match_real_opens_and_browser_identity(self):
        node = '/dev/dri/renderD128'
        limits = dict(requested_render_node=node, render_device_exception=node + ' WRITE_FILE;')
        prepared = dict(protection='data-writes-denied', limits=json.dumps(limits))
        opens = (17, errno.ENXIO, errno.EACCES)
        correlate_render_grant(prepared, opens, 17, node, node)
        for wrong in ((16, errno.ENXIO, errno.EACCES), (17, errno.EACCES, errno.EACCES),
                      (17, errno.ENXIO, errno.ENXIO)):
            with self.assertRaises(AssertionError):
                correlate_render_grant(prepared, wrong, 17, node, node)
        for wrong in ({**limits, 'requested_render_node': '/dev/dri/renderD129'},
                      {**limits, 'render_device_exception': ''}):
            with self.assertRaises(AssertionError):
                correlate_render_grant(dict(prepared, limits=json.dumps(wrong)), opens, 17, node, node)

    def test_denied_reports_require_two_denied_opens_and_no_render_exception(self):
        opens = (17, errno.EACCES, errno.EACCES)
        for requested in (None, '/dev/dri/renderD255'):
            with self.subTest(requested=requested):
                limits = dict(gpu_pictures='GPU pictures not requested') if requested is None else dict(
                    requested_render_node=requested,
                    gpu_pictures='GPU pictures unavailable: selected render node unavailable')
                prepared = dict(protection='data-writes-denied', limits=json.dumps(limits))
                correlate_render_grant(prepared, opens, 17, requested, None)
                for allowed in ((17, errno.ENXIO, errno.EACCES), (17, errno.EACCES, errno.ENXIO)):
                    with self.assertRaises(AssertionError):
                        correlate_render_grant(prepared, allowed, 17, requested, None)
                bad_limits = (
                    {**limits, 'render_device_exception': '/dev/dri/renderD128 WRITE_FILE;'},
                    {**limits, 'requested_render_node': '/dev/dri/renderD128'},
                    {**limits, 'gpu_pictures': 'GPU pictures available: display-less DMA-BUF'},
                )
                for wrong in bad_limits:
                    with self.assertRaises(AssertionError):
                        correlate_render_grant(dict(prepared, limits=json.dumps(wrong)), opens, 17, requested, None)

    def test_real_launch_loop_keeps_distinct_selection_receipts(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            with patch('guest_lock_probe.stage_render_grant_runtime'), \
                 patch('guest_lock_probe.observe_render_grant_launch') as observe:
                render_grant_launch(root / 'out', root)
                self.assertEqual([(args[1].name, *args[2:]) for args, _ in observe.call_args_list], [
                    ('selected', '/dev/dri/renderD128', '/dev/dri/renderD128'),
                    ('no-selection', None, None),
                    ('missing-node', '/dev/dri/renderD255', None),
                ])

    def test_expected_guest_accepts_the_supplied_validated_target(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            evidence = root / 'evidence'
            with patch('guest_lock_probe.WORK', root), patch('guest_lock_probe.validate_output') as validate, \
                 patch('guest_lock_probe.os.getuid', return_value=1000), \
                 patch('guest_lock_probe.os.uname', return_value=SimpleNamespace(nodename='alloy-gm-lock-next')), \
                 patch.dict('os.environ', TMPDIR='/home/builder/work/tmp'), \
                 patch('guest_lock_probe.Fixtures'), patch('guest_lock_probe.package_proof', return_value=[]) as proof, \
                 patch('builtins.print'):
                main(['--out', str(root / 'out'), '--check', 'package',
                      '--evidence', str(evidence), '--expected-hostname', 'alloy-gm-lock-next'])
                validate.assert_called_once_with(root, root / 'out')
                proof.assert_called_once()
                result = json.loads((evidence / 'results.json').read_text())
                self.assertEqual(result['expected_hostname'], 'alloy-gm-lock-next')
                self.assertEqual(result['status'], 'passed')

    def test_expected_guest_rejects_mismatch_before_evidence_creation(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            evidence = root / 'evidence'
            with patch('guest_lock_probe.WORK', root), \
                 patch('guest_lock_probe.validate_output') as validate, \
                 patch('guest_lock_probe.os.getuid', return_value=1000), \
                 patch('guest_lock_probe.os.uname', return_value=SimpleNamespace(nodename='other-guest')), \
                 patch.dict('os.environ', TMPDIR='/home/builder/work/tmp'):
                with self.assertRaisesRegex(AssertionError, 'Expected guest alloy-gm-lifetime'):
                    main(['--out', str(root / 'out'), '--check', 'baseline',
                          '--evidence', str(evidence), '--expected-hostname', 'alloy-gm-lifetime'])
                validate.assert_called_once_with(root, root / 'out')
                self.assertFalse(evidence.exists())

    def test_expected_guest_does_not_bypass_workspace_validation(self):
        with patch('guest_lock_probe.validate_output', side_effect=RuntimeError('invalid workspace')):
            with self.assertRaisesRegex(RuntimeError, 'invalid workspace'):
                main(['--out', '/unowned/out', '--check', 'baseline', '--evidence', '/unowned/evidence',
                      '--expected-hostname', 'alloy-gm-lifetime'])

    def test_expected_guest_still_rejects_root(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            with patch('guest_lock_probe.WORK', root), patch('guest_lock_probe.validate_output'), \
                 patch('guest_lock_probe.os.getuid', return_value=0), \
                 patch('guest_lock_probe.os.uname', return_value=SimpleNamespace(nodename='alloy-gm-lifetime')), \
                 patch.dict('os.environ', TMPDIR='/home/builder/work/tmp'):
                with self.assertRaisesRegex(AssertionError, 'unprivileged'):
                    main(['--out', str(root / 'out'), '--check', 'baseline',
                          '--evidence', str(root / 'evidence'), '--expected-hostname', 'alloy-gm-lifetime'])

    def test_inventory_errors_fail(self):
        with tempfile.TemporaryDirectory() as directory:
            with self.assertRaises(FileNotFoundError):
                inventory([Path(directory) / 'missing'])

    def test_inventory_does_not_follow_or_exclude_symlinks(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'alias').symlink_to(root / 'missing')
            result = inventory([root])
            self.assertEqual(result[str(root / 'alias')][-1], str(root / 'missing'))
            (root / 'new').write_text('new durable content')
            with self.assertRaises(AssertionError):
                inventory_equal(result, inventory([root]))

    def test_helper_or_missing_process_limit_is_not_accepted(self):
        report = dict(filesystem='data-writes-denied', scratch='verified-tmpfs',
            sandbox=json.dumps(dict(route='setuid')), limits='{}')
        with self.assertRaises(AssertionError):
            protected(report)

    def test_role_does_not_confuse_browser_with_subprocess(self):
        self.assertEqual(role_of(dict(argv='engine --type=renderer --x=y')), 'renderer')
        self.assertEqual(role_of(dict(argv='host --alloy-supervisor')), 'supervisor')
        self.assertEqual(role_of(dict(argv='engine')), 'browser')

    def test_bus_count_excludes_only_explicit_control_senders(self):
        text = ('method call sender=:1.1 member=ListNames\n'
                'method call sender=:1.10 member=Unexpected\n')
        self.assertEqual(bus_calls(text, {':1.1'}), ['method call sender=:1.10 member=Unexpected'])

    def test_bus_observation_waits_for_marker_after_delayed_guest_call(self):
        path = Mock()
        path.read_text.side_effect = ['', 'method call sender=:1.9 member=Unexpected\n',
                                     'method call sender=:1.9 member=Unexpected\nBARRIER\n']
        monitor = Mock()
        monitor.poll.return_value = None
        with patch('guest_lock_probe.time.sleep'):
            text = wait_bus_output(path, monitor, lambda value: 'BARRIER\n' in value)
        self.assertEqual(len(bus_calls(text, set())), 1)
        self.assertEqual(path.read_text.call_count, 3)

    def test_bus_observation_rejects_monitor_exit_before_barrier(self):
        path, monitor = Mock(), Mock()
        path.read_text.return_value = ''
        monitor.poll.return_value = 1
        with self.assertRaisesRegex(AssertionError, 'monitor exited'):
            wait_bus_output(path, monitor, lambda value: 'BARRIER\n' in value)


if __name__ == '__main__':
    unittest.main()
