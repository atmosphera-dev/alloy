#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Consumer acceptance of the userns-only Linux guest write boundary."""
import argparse
import array
from contextlib import contextmanager
import hashlib
import json
import os
import errno
from pathlib import Path
import re
import select
import shlex
import signal
import socket
import stat
import subprocess
import sys
import tempfile
import time

from workspace import validate_output, workspace_path
from guest_test_support.fixtures import Fixtures
from guest_test_support.session import Client, process_role
from guest_test_support.scratch import scratch_view, scratch_receipt, scratch_reclaimed
from guest_test_support.native_consumer import native_consumer_executable
from guest_test_support.certificate import stage_nss_certificate
from guest_test_support.media.client import Client as MediaClient

REPO = Path(__file__).resolve().parents[1]
WORK = workspace_path(REPO)


def run(command, **kwargs):
    try:
        return subprocess.run(list(map(str, command)), check=True, text=True, **kwargs)
    except subprocess.CalledProcessError as error:
        if error.stderr:
            error.add_note(error.stderr)
        raise


def snapshot(pid):
    # Observations require root for nondumpable sandbox entries. The application
    # and browser themselves always run unprivileged, with no ptrace relaxation.
    code = r'''
import json,os,pathlib,sys
pending=[int(sys.argv[1])]; seen=set(); rows=[]
while pending:
    pid=pending.pop()
    if pid in seen: continue
    seen.add(pid); p=pathlib.Path('/proc')/str(pid)
    try:
        threads=[]
        for task in (p/'task').iterdir():
            try:
                pending.extend(map(int,(task/'children').read_text().split()))
                threads.append((task/'comm').read_text().rstrip('\n'))
            except FileNotFoundError: pass
        exe=str((p/'exe').resolve(strict=True))
        if pathlib.Path(exe).name not in ('alloy_guest_host','alloy_guest_engine'): continue
        arguments=[os.fsdecode(a) for a in (p/'cmdline').read_bytes().split(b'\0') if a]
        argv=' '.join(arguments)
        status=dict(line.split(':',1) for line in (p/'status').read_text().splitlines())
        fds={}
        for fd in (p/'fd').iterdir():
            try: fds[fd.name]=str(fd.readlink())
            except FileNotFoundError: pass
        rows.append(dict(pid=pid,exe=exe,argv=argv,arguments=arguments,threads=threads,status={k:v.strip() for k,v in status.items()},
            fds=fds,maps=(p/'maps').read_text(),oom_score_adj=int((p/'oom_score_adj').read_text()),
            namespaces={n:str((p/'ns'/n).readlink()) for n in ('user','pid','net')},
            apparmor=(p/'attr/current').read_text().strip()))
    except (FileNotFoundError,ProcessLookupError): pass
print(json.dumps(rows))
'''
    return json.loads(run(['sudo', '-n', 'python3', '-c', code, pid], capture_output=True).stdout)


class Members:
    def __init__(self, pid):
        self.rows = snapshot(pid)
        self.handles = []
        for row in self.rows:
            try:
                self.handles.append((row, os.pidfd_open(row['pid'])))
            except ProcessLookupError:
                pass

    def kill(self, role):
        targets = [(r, fd) for r, fd in self.handles if role_of(r) == role]
        assert targets, (role, self.rows)
        for _, fd in targets:
            try:
                signal.pidfd_send_signal(fd, signal.SIGKILL)
            except PermissionError:
                # Transfer the already-pinned identity, never a numeric PID,
                # to the dedicated guest's root fixture for the test account.
                channel, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
                code = ('import array,signal,socket; s=socket.socket(fileno=0); '
                        'm,c,f,a=s.recvmsg(1,socket.CMSG_SPACE(4)); '
                        'v=array.array("i"); v.frombytes(c[0][2]); '
                        'signal.pidfd_send_signal(v[0],signal.SIGKILL)')
                helper = subprocess.Popen(['sudo', '-n', 'python3', '-c', code], stdin=child)
                child.close()
                channel.sendmsg([b'K'], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array('i', [fd]))])
                channel.close()
                assert helper.wait(timeout=15) == 0
        return [r['pid'] for r, _ in targets]

    def exited(self):
        deadline = time.monotonic() + 40
        for row, fd in self.handles:
            poll = select.poll()
            poll.register(fd, select.POLLIN)
            assert poll.poll(max(0, int((deadline - time.monotonic()) * 1000))), row

    def close(self):
        for _, fd in self.handles:
            os.close(fd)

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.close()


def role_of(row):
    arguments = row.get('arguments')
    if arguments is None:
        arguments = shlex.split(row['argv'])  # Legacy synthetic receipts only.
    return process_role([os.fsencode(field) for field in arguments], row.get('exe'),
                        lambda: row.get('threads', ()))


def scratch_of(rows):
    roots = {(r['pid'], int(fd), target) for r in rows if role_of(r) == 'supervisor'
             for fd, target in r['fds'].items() if target == '/dev/shm'}
    assert len(roots) == 1, roots
    pid, fd, _ = roots.pop()
    return pid, fd, str(scratch_view(pid))


def assert_no_runtime_entries(out):
    # This task machine runs only this driver's sessions. A process orphaned out
    # of the app's ancestry must not evade the late-admission/close observation.
    code = r'''
import json,pathlib,sys
allowed={str(pathlib.Path(sys.argv[1])/n) for n in ('alloy_guest_host','alloy_guest_engine')}
rows=[]
for p in pathlib.Path('/proc').iterdir():
    if not p.name.isdecimal(): continue
    try:
        exe=str((p/'exe').resolve(strict=True))
        if exe in allowed: rows.append(dict(pid=int(p.name),exe=exe))
    except (FileNotFoundError,ProcessLookupError): pass
print(json.dumps(rows))
'''
    rows = json.loads(run(['sudo', '-n', 'python3', '-c', code, out], capture_output=True).stdout)
    assert not rows, rows


def protected(report):
    assert report['filesystem'] == 'data-writes-denied', report
    assert report['scratch'] == 'verified-tmpfs', report
    native = json.loads(report['sandbox'])
    assert native['route'] == 'userns' and native['renderer']['seccomp'] == 2, native
    assert native['renderer']['no_new_privs'], native
    assert native['renderer']['effective_capabilities_decimal'] == '0', native
    assert native['setuid_helper'] == 'never-used-in-guest-mode', native
    limits = json.loads(report['limits'])
    assert 'not-isolated-from-other-same-user-processes' in limits['process_isolation'], limits
    assert 'no truncate' in limits['procfs_exception'], limits
    return native


def inventory(roots):
    # No traversal exclusions. Do not follow symlinks into unrelated trees.
    # Errors fail the inventory rather than masquerading as an empty directory.
    result = {}
    def visit(path):
        info = path.lstat()
        value = [stat.S_IFMT(info.st_mode), stat.S_IMODE(info.st_mode), info.st_uid,
                 info.st_gid, info.st_size, info.st_mtime_ns]
        if stat.S_ISREG(info.st_mode):
            digest = hashlib.sha256()
            with path.open('rb') as stream:
                for block in iter(lambda: stream.read(1024 * 1024), b''):
                    digest.update(block)
            value.append(digest.hexdigest())
        elif stat.S_ISLNK(info.st_mode):
            value.append(str(path.readlink()))
        result[str(path)] = value
        if stat.S_ISDIR(info.st_mode):
            for child in sorted(path.iterdir()):
                visit(child)
    for root in roots:
        visit(root)
    return result


def root_inventory(roots):
    # Reuse exactly the same inventory function under sudo for the disposable
    # account's mode-0700 home and system temporary roots.
    import inspect
    code = ('import hashlib,json,stat\nfrom pathlib import Path\n' +
            inspect.getsource(inventory) + '\nprint(json.dumps(inventory([Path(p) for p in ' +
            repr(list(map(str, roots))) + '])))')
    return json.loads(run(['sudo', '-n', 'python3', '-c', code], capture_output=True).stdout)


def inventory_equal(before, after):
    changed = {p: {'before': before.get(p), 'after': after.get(p)}
               for p in before.keys() | after.keys() if before.get(p) != after.get(p)}
    assert not changed, changed


@contextmanager
def disposable_account(evidence):
    name = 'alloym2-' + str(os.getpid())
    home = Path('/home') / name
    run(['sudo', '-n', 'useradd', '--create-home', '--home-dir', home,
         '--shell', '/usr/sbin/nologin', name])
    try:
        # The cloud image's builder home is 0750. Permit only this disposable
        # account to traverse that one ancestor, without joining the builder
        # group or making its private home globally readable/traversable.
        run(['sudo', '-n', 'setfacl', '-m', 'u:' + name + ':x', '/home/builder'])
        yield name, home
    finally:
        try:
            abort_account(name)
            run(['sudo', '-n', 'setfacl', '-x', 'u:' + name, '/home/builder'])
        finally:
            run(['sudo', '-n', 'userdel', '--remove', name])


def abort_account(name, launcher=None):
    # The named UID was freshly created by this context and has no other work.
    # Pin before inspecting credentials, and reject an already-exited identity
    # so PID reuse cannot redirect the root fixture's signal.
    code = r'''
import os,pathlib,pwd,select,signal,sys
uid=pwd.getpwnam(sys.argv[1]).pw_uid
for p in pathlib.Path('/proc').iterdir():
    if not p.name.isdecimal(): continue
    fd=-1
    try:
        fd=os.pidfd_open(int(p.name))
        owned=p.stat().st_uid==uid
        poll=select.poll(); poll.register(fd,select.POLLIN)
        if owned and not poll.poll(0): signal.pidfd_send_signal(fd,signal.SIGKILL)
    except (FileNotFoundError,ProcessLookupError): pass
    finally:
        if fd>=0: os.close(fd)
if int(sys.argv[2]):
    try:
        fd=os.pidfd_open(int(sys.argv[2]))
        signal.pidfd_send_signal(fd,signal.SIGKILL)
        os.close(fd)
    except ProcessLookupError: pass
'''
    # An unreaped direct Popen child cannot have its number recycled. This is
    # only our sudo launcher, never a guest-supplied process identifier.
    pid = launcher.pid if launcher is not None and launcher.poll() is None else 0
    run(['sudo', '-n', 'python3', '-c', code, name, pid])


def native_roles(rows, sentinel=None):
    engines = [r for r in rows if Path(r['exe']).name == 'alloy_guest_engine']
    assert {'browser', 'zygote', 'renderer', 'gpu-process', 'utility'} <= {role_of(r) for r in engines}, rows
    browser = next(r for r in engines if role_of(r) == 'browser')
    for row in engines:
        assert row['status']['NoNewPrivs'] == '1', row
        caps = int(row['status']['CapEff'], 16)
        if role_of(row) == 'zygote' and row['namespaces']['user'] != browser['namespaces']['user']:
            # Exact-pin SandboxLinux::EngageNamespaceSandbox retains only
            # namespace-local CAP_SYS_ADMIN for each child's PID namespace.
            assert caps & ~(1 << 21) == 0, row
        else:
            assert caps == 0, row
        assert '/dev/shm' not in row['fds'].values(), row
        for fd in ('0', '1', '2'):
            assert row['fds'].get(fd) == '/dev/null', row
        if sentinel:
            assert str(sentinel) not in row['fds'].values(), row
            assert str(sentinel) not in row['maps'], row
        if role_of(row) == 'renderer':
            assert row['status']['Seccomp'] == '2', row
            assert row['namespaces']['user'] != browser['namespaces']['user'], row
            assert row['namespaces']['pid'] != browser['namespaces']['pid'], row
    return [{k: v for k, v in row.items() if k != 'maps'} for row in rows]


def defaults(out, evidence, fixtures):
    results = []
    with disposable_account(evidence) as (name, home):
        # Only the synthetic public CA is an input, prepared before inventory.
        certificate = home / 'fixture-ca.pem'
        run(['sudo', '-n', 'install', '-m', '0644', fixtures.certificate, certificate])
        outside = evidence / 'external-xdg'
        evidence.chmod(0o755)  # Permit only traversal to this owned fixture input.
        outside.mkdir(mode=0o777)
        run(['sudo', '-n', 'chown', name, outside])
        alias = home / 'xdg-alias'
        run(['sudo', '-n', '-u', name, 'ln', '-s', outside, alias])
        run(['sudo', '-n', '-u', name, 'test', '-w', alias])
        roots = [home, outside, Path('/tmp'), Path('/var/tmp')]
        baseline = root_inventory(roots)
        for death in ('close', 'browser', 'xdg-alias'):
            prefix = ['sudo', '-n', '-u', name, 'env', '-i', 'PATH=/usr/bin:/bin',
                      'LANG=C.UTF-8', 'HOME=' + str(home), 'LD_LIBRARY_PATH=' + str(out)]
            if death == 'xdg-alias':
                prefix += [key + '=' + str(alias) for key in
                           ('XDG_CONFIG_HOME', 'XDG_CACHE_HOME', 'XDG_DATA_HOME',
                            'XDG_STATE_HOME', 'XDG_RUNTIME_DIR')]
            with Client(out, evidence / ('defaults-' + death), launch_prefix=prefix,
                        launch_environment=os.environ,
                        abort_callback=lambda process: abort_account(name, process)) as client:
                report = client.start(policy='manual', required='data-writes-denied')
                protected(report)
                rows = snapshot(client.process.pid)
                scratch_pid, _, scratch = scratch_of(rows)
                private_mount = scratch_receipt(scratch_pid)
                with (evidence / ('defaults-' + death + '-certificate.log')).open('x') as certificate_log:
                    for relative in ('home/.pki/nssdb', 'data/pki/nssdb'):
                        stage_nss_certificate(scratch_pid, relative, certificate, name, certificate_log)
                client.send('accept guest')
                client.active()
                page = client.page(fixtures.base + '/smoke', 'Internet - Alloy smoke fixture')
                # HTTPS success is observed by page load, not just trust input.
                client.wait('guest', 'load', lambda v: v['view'] == page['view'] and v['status'] == 200)
                inventory_equal(baseline, root_inventory(roots))
                with Members(client.process.pid) as members:
                    roles = native_roles(members.rows)
                    if death != 'browser':
                        client.send('close guest')
                        client.closed()
                    else:
                        members.kill('browser')
                        client.closed(reason='failed')
                    members.exited()
                client.finish()
                assert_no_runtime_entries(out)
                inventory_equal(baseline, root_inventory(roots))
                assert not Path(scratch).exists(), scratch
                scratch_reclaimed(private_mount)
                results.append(dict(case='real-default-' + death, page=page, report=report,
                                    processes=roles, unchanged_paths=len(baseline)))
        (evidence / 'real-default-inventory.json').write_text(json.dumps(baseline, indent=2) + '\n')
    return results


def lifecycle(out, evidence, fixtures):
    rows = []
    sentinel = evidence / 'inherited-disk-sentinel'
    sentinel.write_bytes(b'UNCHANGED-DURABLE-SENTINEL')
    env = dict(os.environ, ALLOY_FIXTURE_DISK_CAPABILITY=str(sentinel))
    for death in ('close', 'browser', 'supervisor', 'app', 'renderer', 'gpu-process', 'scratch'):
        with Client(out, evidence / ('lifetime-' + death), launch_environment=env) as client:
            client.wait('driver', 'inherited-capability')
            report = client.start(required='data-writes-denied')
            protected(report)
            client.active()
            page = client.page(fixtures.base + '/title/LOCK_BEFORE', 'LOCK_BEFORE')
            with Members(client.process.pid) as members:
                roles = native_roles(members.rows, sentinel)
                scratch_pid, _, scratch = scratch_of(members.rows)
                private_mount = scratch_receipt(scratch_pid)
                if death == 'app':
                    client.abort()
                elif death == 'close':
                    # Admission and Close race on the supervisor sequence.
                    client.send('create guest ' + fixtures.base + '/title/LATE_CHILD\nclose guest')
                    client.closed()
                elif death == 'scratch':
                    Path(scratch).chmod(0o500)
                    client.closed(reason='failed')
                else:
                    members.kill(death)
                    if death in ('browser', 'supervisor'):
                        client.closed(reason='failed')
                    else:
                        time.sleep(1)
                        client.send(f'navigate guest {page["view"]} {fixtures.base}/title/LOCK_RECOVERED')
                        client.wait('guest', 'title', lambda v: v['title'] == 'LOCK_RECOVERED')
                        native_roles(snapshot(client.process.pid), sentinel)
                        client.send('close guest')
                        client.closed()
                members.exited()
            if death != 'app':
                client.finish()
            assert_no_runtime_entries(out)
            assert sentinel.read_bytes() == b'UNCHANGED-DURABLE-SENTINEL'
            assert not Path(scratch).exists(), scratch
            scratch_reclaimed(private_mount)
            rows.append(dict(case='lifetime-' + death, report=report, processes=roles))
    return rows


def mode_and_app(out, evidence, fixtures):
    rows = []
    with Client(out, evidence / 'encrypted-app', encrypted_app=True) as client:
        client.wait('app', 'initialized')
        client.send('app ' + fixtures.base + '/set-cookie')
        client.wait('app', 'title', lambda v: v['title'] == 'COOKIE_SET')
        first = client.start(name='memory', required='data-writes-denied')
        protected(first)
        client.active('memory')
        client.page(fixtures.base + '/set-cookie', 'COOKIE_SET', 'memory')
        client.page(fixtures.base + '/cookie', 'COOKIE_PRESENT', 'memory')
        second = client.start(name='stateless', mode='stateless', required='data-writes-denied')
        protected(second)
        client.active('stateless')
        client.page(fixtures.base + '/set-cookie', 'COOKIE_REFUSED', 'stateless')
        client.send('close stateless')
        client.closed('stateless')
        client.page(fixtures.base + '/cookie', 'COOKIE_PRESENT', 'memory')
        client.send('close memory')
        client.closed('memory')
        client.send('app ' + fixtures.base + '/cookie')
        client.wait('app', 'title', lambda v: v['title'] == 'COOKIE_PRESENT')
        client.send('app-lock')
        client.wait('app', 'locked', lambda v: v['ok'])
        client.finish()
        profile = client.root / 'app-profile-encrypted'
        assert profile.is_dir() and any(profile.iterdir())
        for path in profile.rglob('*'):
            if path.is_file():
                assert b'alloy_session' not in path.read_bytes(), path
        rows.append(dict(case='memory-stateless-concurrent-encrypted-app-and-lock',
                         memory=first, stateless=second))
    return rows


def pressure(out, evidence, fixtures, *, inodes=False):
    # Remount only the observed enclosure scratch to bound test pressure. The
    # product's normal 1 GiB capacity remains unchanged outside this fixture.
    options = 'size=128m,mode=0700,nosuid,nodev,noexec' + (',nr_inodes=4096' if inodes else '')
    kind = 'inodes' if inodes else 'blocks'
    with Client(out, evidence / ('pressure-' + kind)) as client:
        report = client.start(required='data-writes-denied')
        protected(report)
        client.active()
        client.page(fixtures.base + '/title/BEFORE_PRESSURE', 'BEFORE_PRESSURE')
        with Members(client.process.pid) as members:
            pid, fd, scratch = scratch_of(members.rows)
            run(['sudo', '-n', 'nsenter', '--mount=/proc/' + str(pid) + '/ns/mnt',
                 'mount', '-o', 'remount,' + options, '/dev/shm'])
            scratch_receipt(pid)  # Pressure must preserve every protection flag.
            code = r'''
import errno,json,os,sys
p='/proc/'+sys.argv[1]+'/fd/'+sys.argv[2]
assert os.stat(p).st_dev != os.stat('/dev/shm').st_dev
assert os.statvfs(p).f_blocks*os.statvfs(p).f_frsize <= 128*1024*1024
root=os.open(p,os.O_RDONLY|os.O_DIRECTORY)
total=0
try:
    if sys.argv[3]=='inodes':
        while True:
            fd=os.open('pressure-'+str(total),os.O_WRONLY|os.O_CREAT|os.O_EXCL,0o600,dir_fd=root)
            os.close(fd)
            total+=1
    else:
        fd=os.open('pressure-fixture',os.O_WRONLY|os.O_CREAT|os.O_EXCL,0o600,dir_fd=root)
        try:
            while True: total+=os.write(fd,b'X'*(1024*1024))
        finally: os.close(fd)
except OSError as e:
    assert e.errno==errno.ENOSPC,e
    if sys.argv[3]=='inodes': assert os.fstatvfs(root).f_bavail>0
finally: os.close(root)
print(json.dumps(dict(amount=total,resource=sys.argv[3],error='ENOSPC')))
'''
            # The tmpfs owner namespace maps builder, not outside root. Fill as
            # that unprivileged owner rather than inventing another UID grant.
            filled = json.loads(run(['python3', '-c', code, pid, fd, kind], capture_output=True).stdout)
            client.closed(reason='failed')
            members.exited()
        client.finish()
    return [dict(case='private-tmpfs-' + kind + '-ENOSPC-ends-session-without-disk-fallback', report=report, fill=filled)]


def wait_bus_output(path, monitor, predicate):
    deadline = time.monotonic() + 10
    while True:
        text = path.read_text()
        if predicate(text):
            return text
        assert monitor.poll() is None, 'D-Bus monitor exited before observation completed'
        assert time.monotonic() < deadline, 'D-Bus observation barrier timed out'
        time.sleep(0.01)


def bus_calls(text, controls):
    return [line for line in text.splitlines() if line.startswith('method call ') and
            not any('sender=' + sender + ' ' in line for sender in controls)]


def bus_barrier(address, path, monitor):
    reply = run(['dbus-send', '--bus=' + address, '--dest=org.freedesktop.DBus', '--print-reply',
                 '/org/freedesktop/DBus', 'org.freedesktop.DBus.ListNames'], capture_output=True).stdout
    sender = re.search(r'destination=(:[0-9]+\.[0-9]+)', reply).group(1)
    # Finished guest processes must have no live bus connections whose queued
    # traffic could arrive after the marker. BecomeMonitor relinquishes its name.
    assert set(re.findall(r'string "([^"]+)"', reply)) == {sender, 'org.freedesktop.DBus'}, reply
    text = wait_bus_output(path, monitor, lambda text: any(
        'sender=' + sender + ' ' in line and 'member=ListNames' in line
        for line in text.splitlines() if line.endswith('member=ListNames')))
    return sender, text


def native_writers(out, evidence, fixtures):
    with native_consumer_executable(out) as executable:
        return _native_writers(out, evidence, fixtures, executable)


def _native_writers(out, evidence, fixtures, executable):
    run(['gcc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', REPO / 'src',
         REPO / 'tools/testdata/guest-lock/native-writers.c',
         *[REPO / 'src/brave/alloy/guest/linux_lock' / (leaf + '.c')
           for leaf in ('ram_scratch', 'writer_paths', 'landlock')], '-o', executable])
    log = evidence / 'native-writers.log'
    bus_log = evidence / 'native-bus-double.log'
    address = 'unix:path=' + str(evidence / 'native-bus.sock')
    with (evidence / 'native-bus-daemon.log').open('x') as daemon_log, bus_log.open('x') as monitor_log:
        daemon = subprocess.Popen(['dbus-daemon', '--session', '--nofork', '--nopidfile',
            '--print-address=1', '--address=' + address], stdout=subprocess.PIPE, stderr=daemon_log, text=True)
        monitor = None
        try:
            assert daemon.stdout.readline().strip().startswith(address)
            monitor = subprocess.Popen(['stdbuf', '-oL', 'dbus-monitor', '--address', address,
                "type='method_call'"], stdout=monitor_log, stderr=daemon_log)
            wait_bus_output(bus_log, monitor, lambda text: 'member=NameLost\n' in text)
            first_control, observed = bus_barrier(address, bus_log, monitor)
            before = bus_calls(observed, {first_control})
            positive_controls = len(bus_calls(observed, set())) - len(before)
            assert positive_controls > 0, 'Positive service-double control was not observed'
            env = dict(os.environ, DBUS_SESSION_BUS_ADDRESS=address, DBUS_SYSTEM_BUS_ADDRESS=address)
            with log.open('x') as stream:
                run([executable, '/usr/bin/python3', REPO / 'tools/testdata/guest-lock/native_writers.py'],
                    env=env, stdout=stream, stderr=subprocess.STDOUT)
            with Client(out, evidence / 'native-bus-client', launch_environment=env,
                        trusted_certificate=fixtures.certificate) as client:
                report = client.start(required='data-writes-denied')
                protected(report)
                client.active()
                client.page(fixtures.base + '/smoke', 'Internet - Alloy smoke fixture')
                client.send('close guest')
                client.closed()
                client.finish()
            final_control, observed = bus_barrier(address, bus_log, monitor)
            assert bus_calls(observed, {first_control, final_control}) == before, bus_log
        finally:
            if monitor is not None:
                monitor.terminate()
                monitor.wait(timeout=15)
            daemon.terminate()
            daemon.wait(timeout=15)
            daemon.stdout.close()
    marker = [line.removeprefix('GUEST_NATIVE_WRITERS ') for line in log.read_text().splitlines()
              if line.startswith('GUEST_NATIVE_WRITERS ')]
    assert len(marker) == 1, log
    return [dict(case='native-fontconfig-NSS-memory-GSettings-and-no-ambient-bus-calls',
                  consumer=json.loads(marker[0]), bus_positive_controls=positive_controls, guest_bus_calls=0)]


def package_proof(out, evidence, fixtures):
    os_release = Path('/etc/os-release').read_text()
    assert 'VERSION_ID="24.04"' in os_release, os_release
    restricted = Path('/proc/sys/kernel/apparmor_restrict_unprivileged_userns').read_text().strip()
    assert restricted == '1', restricted
    name = 'alloy-gm-m2-fixture'
    install = Path('/opt') / name / (out.name + '-' + evidence.name)
    stage = evidence / 'package-root'
    target = stage / install.relative_to('/')
    target.mkdir(parents=True)
    for pattern in ('*.so', '*.so.*', '*.pak', '*.dat', '*.bin', '*.json', 'locales',
                    'alloy_guest_host', 'alloy_guest_engine', 'alloy_guest_sdk_consumer'):
        for source in out.glob(pattern):
            assert not source.is_symlink(), source
            run(['cp', '-a', '--reflink=auto', source, target])
    metadata = stage / 'DEBIAN'
    metadata.mkdir()
    (metadata / 'control').write_text('Package: ' + name + '\nVersion: 0.0.1\nArchitecture: amd64\n'
        'Maintainer: Alloy fixture <fixture@invalid>\nDescription: Disposable M2 acceptance fixture\n')
    deb = evidence / (name + '.deb')
    run(['dpkg-deb', '-Zgzip', '-z1', '--root-owner-group', '--build', stage, deb])
    policy = Path('/etc/apparmor.d') / name
    loaded = False
    try:
        run(['sudo', '-n', 'dpkg', '-i', deb])
        assert not (install / 'chrome-sandbox').exists()
        with Client(install, evidence / 'package-unprofiled') as client:
            report = client.start(policy='manual', required='data-writes-denied')
            unprofiled_report = report
            assert report['filesystem'] == 'unavailable', report
            assert report['limits'].startswith('guest lifetime unavailable:'), report
            assert any(operation in report['limits'] for operation in
                       ('clone3(', 'PID enclosure /proc/self/')), report
            assert not any(role_of(r) == 'renderer' for r in snapshot(client.process.pid))
            client.send('create guest ' + fixtures.base + '/title/NEVER_ADMITTED')
            assert client.wait('guest', 'create-queued')['ok'] is False
            client.send('close guest')
            client.closed(reason='failed')
            client.finish()
        template = (REPO / 'packaging/linux/alloy-guest.apparmor.in').read_text()
        template = template.replace('@@PROFILE@@', name).replace('@@BOOTSTRAP@@', str(install / 'alloy_guest_host'))
        template = template.replace('@@ENGINE@@', str(install / 'alloy_guest_engine'))
        template = template.replace('@@APP@@', str(install / 'alloy_guest_sdk_consumer'))
        packaged_policy = stage / policy.relative_to('/')
        packaged_policy.parent.mkdir(parents=True)
        packaged_policy.write_text(template)
        for script, operation in (('postinst', '-r'), ('prerm', '-R')):
            path = metadata / script
            path.write_text('#!/bin/sh\nset -e\nif [ -d /sys/module/apparmor ]; then\n'
                            f'  apparmor_parser {operation} {policy}\nfi\n')
            path.chmod(0o755)
        profiled = evidence / (name + '-profiled.deb')
        run(['dpkg-deb', '-Zgzip', '-z1', '--root-owner-group', '--build', stage, profiled])
        run(['sudo', '-n', 'dpkg', '-i', profiled])
        loaded = True
        with Client(install, evidence / 'package-profiled') as client:
            report = client.start(required='data-writes-denied')
            protected(report)
            client.active()
            page = client.page(fixtures.base + '/title/APPARMOR_PACKAGE_PAGE', 'APPARMOR_PACKAGE_PAGE')
            roles = native_roles(snapshot(client.process.pid))
            assert any(name in r['apparmor'] for r in roles if role_of(r) == 'browser')
            client.send('close guest')
            client.closed()
            client.finish()
        return [dict(case='ubuntu-24.04-real-deb-unprofiled-refusal-profiled-page',
                     unprofiled_reason=unprofiled_report['limits'], unprofiled_report=unprofiled_report,
                     restricted_userns=restricted, page=page, report=report, processes=roles)]
    finally:
        # prerm unloads the exact package-owned policy before dpkg removes it.
        run(['sudo', '-n', 'dpkg', '--purge', name])
        if loaded:
            assert not policy.exists()


RENDER_GRANT_CASES = (
    ('selected', '/dev/dri/renderD128', '/dev/dri/renderD128'),
    ('no-selection', None, None),
    # This request passes SDK path validation but cannot grant a node. Paths
    # such as /dev/null and /dev/dri/card0 fail before a session/report exists.
    ('missing-node', '/dev/dri/renderD255', None),
)


def correlate_render_grant(prepared, receipt, browser_pid, requested, granted):
    pid, d128, d129 = receipt
    assert pid == browser_pid, (receipt, browser_pid)
    # Synthetic device nodes have the right inodes but no live driver. Only
    # the granted write-open may get as far as device dispatch.
    for node, error in (('/dev/dri/renderD128', d128), ('/dev/dri/renderD129', d129)):
        expected = (0, errno.ENODEV, errno.ENXIO) if node == granted else (errno.EACCES,)
        assert error in expected, (node, error, receipt)
    assert prepared['protection'] == 'data-writes-denied', prepared
    limits = json.loads(prepared['limits'])
    if requested is None:
        assert 'requested_render_node' not in limits, prepared
        assert limits.get('gpu_pictures') == 'GPU pictures not requested', prepared
    else:
        assert limits.get('requested_render_node') == requested, prepared
    if granted is None:
        assert 'render_device_exception' not in limits, prepared
        if requested is not None:
            assert limits.get('gpu_pictures') == 'GPU pictures unavailable: selected render node unavailable', prepared
    else:
        assert limits.get('render_device_exception', '').startswith(granted + ' WRITE_FILE;'), prepared


def stage_render_grant_runtime(out, stage):
    for source in out.iterdir():
        if source.name in ('locales', 'alloy_guest_host', 'alloy_guest_media_consumer') or \
                source.suffix in ('.pak', '.bin', '.dat', '.json') or '.so' in source.name:
            run(['cp', '-a', '--reflink=auto', source, stage])
    run(['cp', out / 'alloy_guest_render_grant_fixture', stage / 'alloy_guest_engine'])


def render_grant_launch(out, evidence):
    # The assigned guest's browser AppArmor profile applies to SDK executables
    # under src/out/<build>/. Keep the disposable runtime under that same
    # profile instead of changing the guest's policy or weakening startup.
    with tempfile.TemporaryDirectory(prefix='Render_Grant_', dir=out.parent) as stage:
        stage = Path(stage)
        stage_render_grant_runtime(out, stage)
        root = evidence / 'render-grant-launch'
        root.mkdir()
        for case, requested, granted in RENDER_GRANT_CASES:
            observe_render_grant_launch(stage, root / case, requested, granted)


def observe_render_grant_launch(stage, client_dir, requested, granted):
    client_dir.mkdir()
    client = MediaClient(stage, client_dir, arguments=['--gpu-adapter', requested] if requested else [])
    try:
        prepared = client.wait('prepared', timeout=20)
        assert prepared['protection'] == 'data-writes-denied', prepared
        browsers = [r for r in snapshot(client.process.pid) if role_of(r) == 'browser' and
                    r['exe'] == str(stage / 'alloy_guest_engine')]
        assert len(browsers) == 1, browsers
        pid = browsers[0]['pid']
        receipt = tuple(map(int, run(['sudo', '-n', 'cat', scratch_view(pid) / 'alloy-render-grant-fixture'],
                                      capture_output=True).stdout.split()))
        status = run(['sudo', '-n', 'cat', f'/proc/{pid}/status'], capture_output=True).stdout
        inner_pid = int(next(line for line in status.splitlines() if line.startswith('NSpid:')).split()[-1])
        (client_dir / 'receipt.json').write_text(json.dumps(dict(prepared=prepared, opens=receipt,
                                                                pid=pid, inner_pid=inner_pid), indent=2) + '\n')
        correlate_render_grant(prepared, receipt, inner_pid, requested, granted)
        client.finish()
    finally:
        client.dispose()


def verify_render_grant(out, evidence):
    """Run the selected-node test with both kernel fixture inodes required."""
    log = evidence / 'render-grant.log'
    with log.open('w') as output:
        run(['bash', REPO / 'tools/run_guest_lock_unittests.sh',
             out / 'alloy_guest_lock_unittests',
             '--launch', Path(__file__).resolve(), out, evidence,
             '--gtest_filter=LinuxLockTest.SelectedRenderGrantDoesNotAuthorizeOtherNodesOrDiskWrites',
             '--test-launcher-retry-limit=0', '--test-launcher-jobs=1',
             '--test-launcher-print-test-stdio=always'], stdout=output,
            stderr=subprocess.STDOUT, timeout=240)
    return dict(case='two-node-render-grant-bootstrap-to-sdk', status='passed', log=log.name,
                receipts={case: f'render-grant-launch/{case}/receipt.json'
                          for case, _, _ in RENDER_GRANT_CASES})


def main(argv=None):
    if (argv is None and len(sys.argv) == 5 and sys.argv[1] == '--fixture-out' and
            sys.argv[3] == '--evidence'):
        assert os.getuid() != 0
        out, evidence = Path(sys.argv[2]).resolve(), Path(sys.argv[4]).resolve()
        validate_output(WORK, out)
        assert evidence.is_relative_to(WORK), evidence
        render_grant_launch(out, evidence)
        return
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--check', choices=('baseline', 'all', 'package', 'render-grant'), required=True)
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--expected-hostname', required=True,
                        help='Exact assigned test guest; workspace validation remains mandatory')
    args = parser.parse_args(argv)
    out = args.out.resolve()
    validate_output(WORK, out)
    evidence = args.evidence.resolve()
    assert evidence.is_relative_to(WORK), evidence
    assert os.environ.get('TMPDIR', '').startswith('/home/builder/work/')
    assert os.getuid() != 0, 'Run browser fixtures as the unprivileged workspace owner'
    assert os.uname().nodename == args.expected_hostname, f'Expected guest {args.expected_hostname}'
    evidence.mkdir(mode=0o700, parents=True, exist_ok=False)
    started = time.monotonic()
    result = dict(check=args.check, expected_hostname=args.expected_hostname, status='running', cases=[])
    try:
        if args.check in ('all', 'render-grant'):
            result['cases'].append(verify_render_grant(out, evidence))
        if args.check in ('baseline', 'all'):
            with Fixtures(REPO, tls_root=evidence / 'tls') as tls:
                result['cases'] += native_writers(out, evidence, tls)
                result['cases'] += defaults(out, evidence, tls)
        if args.check != 'render-grant':
            with Fixtures(REPO) as fixtures:
                if args.check != 'package':
                    result['cases'] += lifecycle(out, evidence, fixtures)
                    result['cases'] += mode_and_app(out, evidence, fixtures)
                    result['cases'] += pressure(out, evidence, fixtures)
                    result['cases'] += pressure(out, evidence, fixtures, inodes=True)
                if args.check in ('all', 'package'):
                    result['cases'] += package_proof(out, evidence, fixtures)
        result['status'] = 'passed'
        print('GUEST_LOCK_PASS', flush=True)
    except BaseException as error:
        result.update(status='failed', error=repr(error))
        raise
    finally:
        result['seconds'] = time.monotonic() - started
        (evidence / 'results.json').write_text(json.dumps(result, indent=2) + '\n')


if __name__ == '__main__':
    main()
