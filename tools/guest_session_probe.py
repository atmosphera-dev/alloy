#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Guest-session SDK, lifecycle, smoke and blocking consumer checks."""
import argparse
import json
import os
from pathlib import Path
import re
import select
import shutil
import socket
import struct
import subprocess
import time
from urllib.parse import urlsplit

from workspace import validate_output, workspace_path
from guest_test_support.display import environment
from guest_test_support.file_watch import times_opened
from guest_test_support.fixtures import Fixtures, tracker_loopback_aliases
from guest_test_support import navigation
from guest_test_support.native_consumer import native_consumer_executable
from guest_test_support.session import (Client, OwnedProcesses, descendants, kill_renderers,
                                       navigate_after_crash, assert_navigation_outcomes)

REPO = Path(__file__).resolve().parents[1]
WORK = workspace_path(REPO)


def fields(values):
    result = b''
    for value in values:
        encoded = value.encode()
        result += struct.pack('!I', len(encoded)) + encoded
    return result


def frame(kind, payload=b'', version=1, session=b'\x01' + b'\0' * 15):
    return struct.pack('!4sHHII16sQQQQQ', b'AGS1', version, kind,
                       len(payload), 0, session, 1, 0, 0, 0, 0) + payload


def incompatible(out, root, kind):
    with native_consumer_executable(out) as driver:
        return _incompatible(out, root, kind, driver)


def _incompatible(out, root, kind, driver):
    env = environment(root, out)
    control, peer = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    handle = None
    process = None
    control.settimeout(120)
    try:
        pinned = root / 'pinned_spawn.o'
        source = REPO / 'src/brave/alloy/guest'
        with (root / 'compile-wire.log').open('x') as log:
            subprocess.run(['gcc', '-std=c11', '-O2', '-I', str(REPO / 'src'), '-c',
                            str(source / 'linux_lock/pinned_spawn.c'), '-o', str(pinned)],
                           stdout=log, stderr=subprocess.STDOUT, check=True)
            subprocess.run(['g++', '-std=c++20', '-Wall', '-Wextra', '-Werror', '-pthread',
                            '-I', str(REPO / 'src'), str(source / 'session/supervisor.cc'),
                            str(REPO / 'tools/guest_test_support/wire_driver.cc'), str(pinned),
                            '-ldl', '-o', str(driver)], stdout=log, stderr=subprocess.STDOUT, check=True)
        process = subprocess.Popen([str(driver), kind], env=env, stdin=peer,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        peer.close()
        handle = os.pidfd_open(process.pid)
        build = 'wrong-build'
        if kind == 'api':
            identity = (out / 'gen/brave/alloy/guest/build_identity.h').read_text()
            version = (out / 'gen/cef/include/cef_version.h').read_text()
            build = re.search(r'ALLOY_GUEST_BUILD_ID "([^"]+)"', identity)[1]
            build = re.search(r'#define CEF_VERSION "([^"]+)"', version)[1] + ':' + build
        payload = fields([build, 'wrong-api', 'memory', 'keep', 'unavailable', '1', '', '127'])
        control.sendall(frame(1, payload, version=2 if kind == 'version' else 1))
        response = control.recv(16384)
        if kind != 'version':
            assert len(response) >= 72 and struct.unpack('!H', response[6:8])[0] == 15, response
            assert response[72:] == b'incompatible', response
        else:
            assert not response, response
        poll = select.poll()
        poll.register(handle, select.POLLIN)
        assert poll.poll(30000), 'incompatible peer did not exit/reap'
        status = process.wait(timeout=30)
        assert status == 0, status
        return {'case': kind + '-mismatch', 'app': process.pid, 'status': status,
                'expected_cleanup': 'failed' if kind == 'version' else 'clean',
                'response': response.hex(), 'admitted': False}
    finally:
        control.close()
        peer.close()
        if process is not None and process.poll() is None:
            process.kill()
            process.wait(timeout=30)
        if handle is not None:
            os.close(handle)


def compile_c(out, evidence):
    with native_consumer_executable(out) as executable:
        return _compile_c(out, evidence, executable)


def _compile_c(out, evidence, executable):
    command = ['gcc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-pthread',
                '-DUSING_CEF_SHARED', '-I', str(WORK / 'src'),
                '-I', str(WORK / 'src/cef'), '-I', str(out / 'gen/cef'),
                str(REPO / 'tools/guest_test_support/sdk_consumer.c'),
                '-L', str(out), '-Wl,-rpath,' + str(out), '-lcef', '-o', str(executable)]
    with (evidence / 'compile-c.log').open('x') as log:
        subprocess.run(command, cwd=WORK, stdout=log, stderr=subprocess.STDOUT, check=True)
    env = environment(evidence / 'c-sdk', out)
    with (evidence / 'c-sdk/run.log').open('x') as log:
        subprocess.run([str(executable)], cwd=out, env=env,
                        stdout=log, stderr=subprocess.STDOUT, check=True, timeout=120)
    assert 'GUEST_C_SDK_PASS' in (evidence / 'c-sdk/run.log').read_text()
    return {'case': 'generated-native-c-sdk', 'passed': True}


def close_and_observe(client, out, name='guest'):
    processes = OwnedProcesses(client.process.pid, out)
    try:
        assert any(v['role'] == 'supervisor' for v in processes.members), processes.members
        client.send('close ' + name)
        client.closed(name)
        processes.exited()
        return processes.members
    finally:
        processes.close()


def foundation(out, evidence, fixtures):
    rows = [compile_c(out, evidence)]
    registration = evidence / 'registration-exit'
    subprocess.run(['gcc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-I', str(REPO / 'src'), '-I', str(WORK / 'src'),
                    str(REPO / 'tools/guest_test_support/registration_exit.c'),
                    *[str(REPO / 'src/brave/alloy/guest/linux_lock' / (leaf + '.c'))
                      for leaf in ('ram_scratch', 'child_launch', 'pinned_spawn')],
                    '-o', str(registration)], check=True)
    with (evidence / 'registration-exit.log').open('x') as log:
        subprocess.run([str(registration)], stdout=log, stderr=subprocess.STDOUT,
                       check=True, timeout=30)
    rows.append({'case': 'original-child-exits-before-registration-or-ack', 'passed': True})
    for kind in ('version', 'build', 'api'):
        rows.append(incompatible(out, evidence / ('incompatible-' + kind), kind))
    with Client(out, evidence / 'terminate-start') as client:
        client.send('start guest terminate-start memory unavailable 1 -')
        client.closed()
        client.send('terminate guest')
        client.wait('guest', 'terminate-called', lambda v: v['state'] == 'CLOSED')
        client.finish()
        assert sum(v['event'] == 'closed' for v in client.events) == 1
        assert not descendants(client.process.pid)
        rows.append({'case': 'terminate-before-launch-and-after-closed', 'completions': 1})
    with Client(out, evidence / 'terminate-admission') as client:
        client.send('start guest manual memory unavailable 1 -')
        deadline = time.monotonic() + 30
        while True:
            processes = OwnedProcesses(client.process.pid, out)
            if any(v['role'] == 'supervisor' for v in processes.members):
                break
            processes.close()
            assert time.monotonic() < deadline, 'No in-flight launch observed'
            time.sleep(0.001)
        try:
            client.send('terminate guest\nterminate guest')
            client.closed()
            processes.exited()
            client.finish()
            assert sum(v['event'] == 'closed' for v in client.events) == 1
            rows.append({'case': 'terminate-in-flight-launch-admission',
                         'owned_processes_exited': processes.members, 'completions': 1})
        finally:
            processes.close()
    with Client(out, evidence / 'terminate-pending-close') as client:
        client.start()
        client.active()
        client.page(fixtures.base + '/hang-close', 'CLOSE_HANDLER_READY')
        processes = OwnedProcesses(client.process.pid, out)
        try:
            client.send('close guest')
            client.wait('guest', 'state', lambda v: v['state'] == 'CLOSING')
            deadline = time.monotonic() + 15
            while not any(v['path'] == '/close-entered' for v in fixtures.requests):
                assert time.monotonic() < deadline, 'Graceful beforeunload did not execute'
                time.sleep(0.01)
            assert not any(v['event'] == 'closed' for v in client.events)
            client.send('terminate guest\nterminate guest')
            client.closed()
            processes.exited()
            client.send('terminate guest')
            client.wait('guest', 'terminate-called', lambda v: v['state'] == 'CLOSED')
            client.finish()
            assert sum(v['event'] == 'closed' for v in client.events) == 1
            rows.append({'case': 'terminate-pending-page-delayed-graceful-close',
                         'owned_processes_exited': processes.members, 'completions': 1})
        finally:
            processes.close()
    with Client(out, evidence / 'terminate-stalled-consumer') as client:
        client.start(policy='stall-title')
        client.active()
        client.page(fixtures.base + '/title/STALL_CONSUMER', 'STALL_CONSUMER')
        processes = OwnedProcesses(client.process.pid, out)
        try:
            client.send('terminate guest')
            # Teardown must not need the blocked callback thread to return.
            processes.exited()
            client.send('resume guest')
            client.closed()
            client.finish()
            assert sum(v['event'] == 'closed' for v in client.events) == 1
            rows.append({'case': 'terminate-tears-down-before-stalled-callback-resumes',
                         'owned_processes_exited': processes.members, 'completions': 1})
        finally:
            processes.close()
    with Client(out, evidence / 'navigation-normalization') as client:
        client.start()
        client.active()
        # A raw host:port is an invalid scheme in pinned CEF. A bare loopback
        # host exercises its actual scheme insertion without requiring port 80
        # to be free or coupling this check to a pre-existing HTTP service.
        client.send('create guest 127.0.0.1/alloy-schemeless-navigation')
        ready = client.wait('guest', 'view-ready')
        page = client.wait('guest', 'load', lambda v: v['view'] == ready['view'])
        assert page['document'] > 0 and page['status'] != -300, page
        after = len(client.events)
        client.send(f'navigate guest {page["view"]} http://[')
        rejected = client.wait('guest', 'navigate-queued', after=after)
        assert rejected['request'] == 0 and rejected['ok'] is False, rejected
        client.send(f'navigate guest {page["view"]} {fixtures.base}/title/VALID_AFTER_INVALID')
        resumed = client.wait('guest', 'title', lambda v: v['title'] == 'VALID_AFTER_INVALID', after=after)
        assert resumed['view'] == page['view'] and resumed['document'] > page['document']
        assert not any(v['event'] == 'load' and v['document'] == page['document'] and v['status'] == -300
                       for v in client.events[after:])
        after = len(client.events)
        client.send('create guest -')
        blank = client.wait('guest', 'view-ready', after=after)
        after = len(client.events)
        client.send(f'navigate guest {blank["view"]} http://[')
        assert client.wait('guest', 'navigate-queued', after=after)['request'] == 0
        client.send(f'navigate guest {blank["view"]} {fixtures.base}/title/VALID_BLANK_OWNER')
        client.wait('guest', 'title', lambda v: v['view'] == blank['view'] and v['title'] == 'VALID_BLANK_OWNER',
                    after=after)
        assert not any(v['event'] == 'load' and v['document'] == 0 for v in client.events[after:])
        close_and_observe(client, out)
        rows.append({'case': 'schemeless-and-invalid-navigation-keeps-session-usable',
                     'page': page, 'invalid_result': rejected})
    with Client(out, evidence / 'commands-during-output') as client:
        client.start()
        client.active()
        client.send('create guest ' + fixtures.base + '/title-flood')
        flooded = client.wait('guest', 'title', lambda v:
                              v['title'].startswith('FLOOD_') and v['title'][6:].isdigit())
        after = len(client.events)
        client.send(f'navigate guest {flooded["view"]} {fixtures.base}/title/COMMAND_PROGRESS')
        client.wait('guest', 'title', lambda v: v['title'] == 'COMMAND_PROGRESS', after=after)
        after = len(client.events)
        client.send(f'navigate guest {flooded["view"]} {fixtures.base}/title-flood')
        client.wait('guest', 'title', lambda v:
                    v['title'].startswith('FLOOD_') and v['title'][6:].isdigit(), after=after)
        processes = close_and_observe(client, out)
        rows.append({'case': 'navigate-and-graceful-close-progress-during-native-output',
                     'owned_processes_exited': processes})
    with Client(out, evidence / 'spawn-descriptor-collision', reserve_descriptors=193) as client:
        client.wait('driver', 'descriptor-ceiling', lambda v: v['last'] == 193)
        client.start()
        client.active()
        client.page(fixtures.base + '/title/DESCRIPTOR_ALIAS_SAFE', 'DESCRIPTOR_ALIAS_SAFE')
        processes = OwnedProcesses(client.process.pid, out)
        try:
            browser = next(v for v in processes.members if v['role'] == 'browser')
            supervisor = next(v for v in processes.members if v['role'] == 'supervisor')
            handles = Path('/proc') / str(browser['pid']) / 'fd'
            assert (handles / '198').readlink() != (handles / '200').readlink(), 'Resource lane aliases control'
            supervisor_control = Path('/proc') / str(supervisor['pid']) / 'fd/198'
            assert supervisor_control.readlink() != (handles / '200').readlink(), 'Spawn source was overwritten'
        finally:
            processes.close()
        close_and_observe(client, out)
        rows.append({'case': 'spawn-sources-alias-reserved-targets', 'ceiling': 193})
    with Client(out, evidence / 'gpu-pending-navigation') as client:
        report = client.start()
        client.active()
        page = client.page(fixtures.base + '/title/GPU_BEFORE_PENDING', 'GPU_BEFORE_PENDING')
        after = len(client.events)
        client.send(f'navigate guest {page["view"]} {fixtures.base}/pending-navigation')
        assert fixtures.navigation_waiting.wait(30), 'Navigation did not reach server'
        processes = OwnedProcesses(client.process.pid, out)
        try:
            has_gpu = any(p['role'] == 'gpu-process' for p in processes.members)
            if report['gpu_pictures'] or has_gpu:
                processes.kill('gpu-process')
                time.sleep(1)
            fixtures.navigation_release.set()
            resumed = client.wait('guest', 'title', lambda v: v['title'] == 'GPU_PENDING_COMPLETED', after=after)
            client.wait('guest', 'load', lambda v: v['document'] == resumed['document'] and v['status'] == 200,
                        after=after)
            close_and_observe(client, out)
            processes.exited()
            rows.append({'case': 'gpu-loss-preserves-pending-navigation' if has_gpu else
                          'cpu-preserves-pending-navigation-without-gpu-process', 'page': resumed})
        finally:
            fixtures.navigation_release.set()
            processes.close()
    with Client(out, evidence / 'lifecycle') as client:
        report = client.start(policy='manual', required='data-writes-denied')
        assert report['filesystem'] == 'data-writes-denied' and report['stream_available']
        assert not report['extensions_unavailable']
        client.send('create guest ' + fixtures.base + '/title/NOT_ADMITTED')
        assert not client.wait('guest', 'create-queued')['ok']
        assert not any('/title/NOT_ADMITTED' in v['path'] for v in fixtures.requests)
        client.send('accept guest')
        client.active()
        page = client.page(fixtures.base + '/title/GUEST_FOUNDATION_DOM', 'GUEST_FOUNDATION_DOM')
        client.wait('guest', 'load', lambda v: v['view'] == page['view'] and v['status'] == 200)
        assert page['document'] > 0
        processes = close_and_observe(client, out)
        after = len(client.events)
        client.send(f'navigate guest {page["view"]} {fixtures.base}/title/STALE_VIEW')
        assert not client.wait('guest', 'navigate-queued', after=after)['ok']
        callback_names = {'prepared', 'state', 'title', 'load', 'navigation-state', 'view-ready', 'view-closed',
                          'closed'}
        callback_threads = {v['thread'] for v in client.events
                            if v['name'] == 'guest' and v['event'] in callback_names}
        assert len(callback_threads) == 1, callback_threads
        rows.append({'case': 'sdk-prepared-active-page-close-stale-view',
                     'page': page, 'processes_exited': processes,
                     'callback_threads': list(callback_threads)})
    for policy, required, reason in (('refuse', 'unavailable', 'closed'),
                                     ('auto', 'read-only-view', 'refused'),
                                     ('queue-close', 'unavailable', 'closed')):
        with Client(out, evidence / ('admission-' + policy + '-' + required)) as client:
            client.start(policy=policy, required=required)
            client.closed(reason=reason)
            assert not any(v['event'] == 'view-ready' for v in client.events)
            rows.append({'case': 'admission-' + policy + '-' + required, 'reason': reason})
    with Client(out, evidence / 'stateless') as client:
        client.start(mode='stateless')
        client.active()
        page = client.page(fixtures.base + '/set-cookie', 'COOKIE_REFUSED')
        close_and_observe(client, out)
        rows.append({'case': 'stateless-context-native-cookie-refusal', 'page': page})
    with Client(out, evidence / 'sharing-and-isolation') as client:
        first = client.start(name='first')
        client.active('first')
        client.page(fixtures.base + '/set-cookie', 'COOKIE_SET', 'first')
        shared = client.page(fixtures.base + '/cookie', 'COOKIE_PRESENT', 'first')
        before = OwnedProcesses(client.process.pid, out)
        second = client.start(name='second')
        client.active('second')
        assert first['id'] != second['id']
        isolated = client.page(fixtures.base + '/cookie', 'COOKIE_ABSENT', 'second')
        both = OwnedProcesses(client.process.pid, out)
        old_pids = {v['pid'] for v in before.members}
        new = [v for v in both.members if v['role'] == 'supervisor' and v['pid'] not in old_pids]
        assert len(new) == 1, both.members
        second_processes = OwnedProcesses(new[0]['pid'], out)
        try:
            second_processes.kill('browser')
            client.closed('second', 'failed')
            second_processes.exited()
            client.page(fixtures.base + '/cookie', 'COOKIE_PRESENT', 'first')
            rows.append({'case': 'shared-context-distinct-sessions-and-crash-groups',
                         'shared': shared, 'isolated': isolated})
            client.send('close first')
            client.closed('first')
            both.exited()
        finally:
            before.close()
            both.close()
            second_processes.close()
    for role in ('browser', 'supervisor', 'renderer', 'gpu-process', 'app'):
        with Client(out, evidence / ('death-' + role)) as client:
            report = client.start()
            client.active()
            page = client.page(fixtures.base + '/title/BEFORE_CRASH', 'BEFORE_CRASH')
            processes = OwnedProcesses(client.process.pid, out)
            try:
                case = 'death-' + role
                if role == 'app':
                    client.abort()
                    processes.exited()
                elif role in ('browser', 'supervisor'):
                    processes.kill(role)
                    client.closed(reason='failed')
                    processes.exited()
                else:
                    # Chromium keeps a spare renderer. End every captured
                    # renderer so the test cannot accidentally kill only the
                    # spare and claim that the page's renderer recovered.
                    if role == 'renderer':
                        killed = processes.kill_all(role)
                    elif report['gpu_pictures'] or any(p['role'] == role for p in processes.members):
                        killed = [processes.kill(role)]
                    else:
                        # Software compositing can still launch a Viz GPU
                        # process. Exercise its death whenever it exists, but
                        # do not claim GPU-death coverage if no process ran.
                        case = 'cpu-navigation-without-gpu-process'
                        killed = []
                    killed_ids = {entry['pid'] for entry in killed}
                    # Observe completion from the original kernel identity,
                    # not an unrelated replacement PID or process-group count.
                    for item, fd in zip(processes.members, processes.handles):
                        if item['pid'] in killed_ids:
                            poll = select.poll()
                            poll.register(fd, select.POLLIN)
                            assert poll.poll(30000), killed
                    time.sleep(1)
                    after = len(client.events)
                    client.send(f'navigate guest {page["view"]} {fixtures.base}/title/AFTER_CRASH')
                    resumed = client.wait('guest', 'title',
                        lambda v: v['title'] == 'AFTER_CRASH', after=after)
                    assert resumed['document'] > page['document']
                    close_and_observe(client, out)
                    processes.exited()
                rows.append({'case': case, 'owned_processes': processes.members})
            finally:
                processes.close()
    with Client(out, evidence / 'flexible-app', flexible=True) as client:
        client.wait('app', 'initialized')
        client.send('app ' + fixtures.base + '/title/FLEXIBLE_BEFORE')
        client.wait('app', 'title', lambda v: v['title'] == 'FLEXIBLE_BEFORE')
        client.start()
        client.active()
        client.page(fixtures.base + '/title/GUEST_IN_FLEXIBLE_APP', 'GUEST_IN_FLEXIBLE_APP')
        close_and_observe(client, out)
        client.send('app ' + fixtures.base + '/title/FLEXIBLE_AFTER')
        client.wait('app', 'title', lambda v: v['title'] == 'FLEXIBLE_AFTER')
        rows.append({'case': 'pre-existing-in-process-cef-context-still-usable'})
    return rows


def recovery(out, evidence, fixtures, client_factory=None, interrupt=None, close_observer=None,
             observe=None):
    """Race the kill, then separately observe exit: one outcome and next-load recovery."""
    client_factory = client_factory or Client
    close_observer = close_observer or close_and_observe
    if interrupt is None:
        def interrupt(client, wait_for_exit):
            processes = OwnedProcesses(client.process.pid, out)
            try:
                return kill_renderers(zip(processes.members, processes.handles), wait_for_exit)
            finally:
                processes.close()
    if observe is None:
        def observe(client):
            processes = OwnedProcesses(client.process.pid, out)
            try:
                return processes.members
            finally:
                processes.close()
    rows = []
    for mode in ('race', 'exited'):
        with client_factory(out, evidence / mode / 'client') as client:
            client.start()
            client.active()
            page = client.page(fixtures.base + '/title/BEFORE_IMMEDIATE_CRASH', 'BEFORE_IMMEDIATE_CRASH')
            client.wait('guest', 'load', lambda value: value['view'] == page['view'] and value['status'] == 200)
            killed = interrupt(client, mode == 'exited')
            observation = navigate_after_crash(client, page['view'],
                fixtures.base + '/title/IMMEDIATE_CRASH_RECOVERED', 'IMMEDIATE_CRASH_RECOVERED')
            assert observation['loaded']['document'] > page['document'], observation
            replacements = [row for row in observe(client) if row['role'] == 'renderer' and
                            row['pid'] not in {item['pid'] for item in killed}]
            assert replacements, 'No replacement renderer after the crash'
            close_observer(client, out)
            client.finish()
            assert_navigation_outcomes(client, observation)
            rows.append(dict(case='renderer-crash-navigation-' + mode, killed=killed,
                             outcomes=observation['outcomes'], replacements=replacements))
    return rows


def smoke(out, evidence, fixtures):
    with Client(out, evidence / 'client') as client:
        client.start()
        client.active()
        page = client.page(fixtures.base + '/smoke', 'Internet - Alloy smoke fixture')
        load = client.wait('guest', 'load', lambda v: v['view'] == page['view'] and v['status'] == 200)
        processes = close_and_observe(client, out)
        return [{'case': 'loopback-internet-title-through-guest', 'page': page,
                 'load': load, 'owned_processes_exited': processes}]


HIDING_RULES = '\n##.alloy-probe-ad\n##.alloy-probe-ad-beside\n'
LISTED_SITE = 'listed.localhost'
BLOCKED_BY_CLIENT = -20


def hiding(client, fixtures):
    """Boxes that the lists name are hidden from the beginning of the first page of a view. In the standard mode
    Brave shows one again that the site's own picture follows; the aggressive mode keeps it hidden."""
    rows = []

    def left(what, mode):
        after = len(client.events)
        client.send('create guest ' + fixtures.base + '/hiding')
        return client.wait('guest', 'title', lambda v: v['title'] == f'HIDING:{what};', after=after), after, mode
    rows.append(left('beside', 'standard'))
    for mode, name in ((0, 'aggressive'), (2, 'allow'), (0, 'aggressive')):
        after = len(client.events)
        client.send(f'adblock-mode guest {mode}')
        assert client.wait('guest', 'adblock-mode', after=after)['ok']
        rows.append(left('alone,beside' if name == 'allow' else '', name))
    after = len(client.events)
    client.send('adblock-mode guest 3')
    assert not client.wait('guest', 'adblock-mode', after=after)['ok']
    time.sleep(4)  # Brave decides at the latest 2.5 seconds after it began to look.
    view, after, _ = rows[-1]
    asked = len(client.events)
    client.send('adblock-mode guest 0')  # Its answer comes after every title so far.
    assert client.wait('guest', 'adblock-mode', after=asked)['ok']
    titles = [row['title'] for row in client.events[after:]
              if row['event'] == 'title' and row['view'] == view['view'] and row['title'].startswith('HIDING:')]
    assert titles[-1] == 'HIDING:;', titles
    return [dict(case='hiding-' + mode, title=row['title']) for row, _, mode in rows]


def whole_page(client, fixtures):
    """In the aggressive mode a site that the lists name does not open at all, and other sites still do."""
    after = len(client.events)
    client.send('adblock-mode guest 0')
    assert client.wait('guest', 'adblock-mode', after=after)['ok']
    said = []
    for site in (urlsplit(fixtures.base)._replace(netloc=LISTED_SITE).geturl(), fixtures.base):
        after = len(client.events)
        client.send(f'create guest {site}/smoke')
        said.append(client.wait('guest', 'load', after=after)['status'])
    assert said == [BLOCKED_BY_CLIENT, 200], said
    return [dict(case='whole-page', statuses=said)]


def blocking(out, evidence, fixtures, data):
    rows = []
    shutil.copytree(data, evidence / 'lists')
    data = evidence / 'lists'
    text = next(data.glob('lists/components/*/list.txt'))
    with text.open('a') as rules:
        rules.write(HIDING_RULES + f'||{LISTED_SITE}^\n')
    with tracker_loopback_aliases():
        for with_data in (False, True):
            label = 'with-data' if with_data else 'without-data'
            with times_opened(text) as opened, Client(
                    out, evidence / label, trusted_certificate=fixtures.certificate) as client:
                client.start(data=data if with_data else None)
                client.active()
                deadline = time.monotonic() + 40
                query = None
                expected = '?keep=1' if with_data else '?fbclid=alloy-query-probe&keep=1'
                while time.monotonic() < deadline:
                    # Match the legacy readiness condition without invoking its
                    # Xvfb/CDP helpers: fresh blank origin plus a startup-idle fence.
                    after = len(client.events)
                    client.send('create guest -')
                    view = client.wait('guest', 'view-ready', after=after)
                    time.sleep(4)
                    client.send(f'navigate guest {view["view"]} {fixtures.base}/query?fbclid=alloy-query-probe&keep=1')
                    query = client.wait('guest', 'title',
                        lambda v: v['view'] == view['view'] and v['title'].startswith('QUERY:'), after=after)
                    if query['title'] == 'QUERY:' + expected:
                        break
                assert query and query['title'] == 'QUERY:' + expected, query
                after = len(client.events)
                client.send('create guest ' + fixtures.base + '/blocking')
                page = client.wait('guest', 'title', lambda v: v['title'].startswith('BLOCKING:'), after=after)
                observed = json.loads(page['title'].removeprefix('BLOCKING:'))
                assert observed['neutral'] is True, observed
                assert observed['outcomes'] == ['error' if with_data else 'load'] * 3, observed
                assert observed['trackerExecuted'] is (not with_data), observed
                if with_data:
                    rows.extend(hiding(client, fixtures))
                    rows.extend(whole_page(client, fixtures))
                close_and_observe(client, out)
                assert opened() == with_data, f'the guest read the lists {opened()} times'
                rows.append({'case': label, 'query_consumer': query, 'script_consumer': observed})
    return rows


def navigation_pair(out, evidence, fixtures, identical):
    first_title = 'REQUEST_B' if identical else 'REQUEST_A'
    second = f'{fixtures.base}/title/REQUEST_B'
    with Client(out, evidence / 'client') as client:
        client.start()
        client.active()
        client.send(f'create guest {fixtures.base}/title/{first_title} {second}')
        view = client.wait('guest', 'view-ready')['view']
        client.wait('guest', 'load', lambda v: v['status'] == 200)
        close_and_observe(client, out)
        client.finish()
        queued = [v for v in client.events if v['event'] == 'navigate-queued']
        outcomes = [v for v in client.events if v['event'] == 'load' and v['view'] == view]
        assert len(queued) == 2 and all(v['ok'] for v in queued), queued
        requests = [v.get('request', 0) for v in queued]
        assert 0 < requests[0] < requests[1], ('distinct returned navigation IDs', queued, outcomes)
        assert [(v.get('request'), v['status']) for v in outcomes] == [
            (requests[0], -3), (requests[1], 200)], ('one outcome per ID', queued, outcomes)
        assert outcomes[0]['document'] == 0 and outcomes[1]['document'] > 0, outcomes
        assert any(v['event'] == 'title' and v['view'] == view and
                   v['document'] == outcomes[1]['document'] and v['title'] == 'REQUEST_B'
                   for v in client.events), client.events
        return [dict(queued=queued, outcomes=outcomes)]


def navigation_controls(out, evidence, fixtures):
    with Client(out, evidence / 'client') as client:
        client.start()
        client.active()
        rows = navigation.run_scenarios(client, fixtures)
        client.finish()
        accepted = navigation.assert_exactly_once(client.events)
        navigation.assert_state_follows_ready(client.events)
        return rows + [dict(case='every-accepted-request-completed-once', requests=accepted)]


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--check', choices=('foundation', 'smoke', 'blocking', 'recovery',
                                           'navigation-pair', 'navigation-identical',
                                           'navigation-controls'), required=True)
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--alloy-data-dir', type=Path)
    args = parser.parse_args(argv)
    out = args.out.resolve()
    validate_output(WORK, out, REPO)
    evidence = args.evidence.resolve()
    if not evidence.is_relative_to(WORK):
        parser.error('Evidence must stay in the assigned disk-backed guest workspace')
    if args.check == 'blocking' and not args.alloy_data_dir:
        parser.error('blocking requires the explicit synthetic --alloy-data-dir')
    evidence.mkdir(parents=True, mode=0o700, exist_ok=False)
    started = time.monotonic()
    result = {'check': args.check, 'out': str(out), 'status': 'running'}
    fixtures = None
    try:
        with Fixtures(REPO, tls_root=evidence / 'tls' if args.check == 'blocking' else None,
                      tracker_https=args.check == 'blocking') as fixtures:
            if args.check == 'foundation':
                rows = foundation(out, evidence, fixtures)
            elif args.check == 'smoke':
                rows = smoke(out, evidence, fixtures)
            elif args.check == 'recovery':
                rows = recovery(out, evidence, fixtures)
            elif args.check in ('navigation-pair', 'navigation-identical'):
                rows = navigation_pair(out, evidence, fixtures, args.check == 'navigation-identical')
            elif args.check == 'navigation-controls':
                rows = navigation_controls(out, evidence, fixtures)
            else:
                rows = blocking(out, evidence, fixtures, args.alloy_data_dir.resolve())
            (evidence / 'fixture-requests.json').write_text(json.dumps(fixtures.requests, indent=2) + '\n')
        result.update(status='passed', cases=rows, seconds=time.monotonic() - started)
        (evidence / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
        marker = {'foundation': 'GUEST_FOUNDATION_PASS', 'smoke': 'GUEST_SMOKE_PASS',
                  'blocking': 'GUEST_BLOCKING_PASS', 'recovery': 'GUEST_RECOVERY_PASS',
                  'navigation-pair': 'GUEST_NAVIGATION_PAIR_PASS',
                  'navigation-identical': 'GUEST_NAVIGATION_IDENTICAL_PASS',
                  'navigation-controls': 'GUEST_NAVIGATION_CONTROLS_PASS'}[args.check]
        print(marker, flush=True)
        return 0
    except BaseException as error:
        result.update(status='failed', error=repr(error), seconds=time.monotonic() - started)
        (evidence / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
        raise
    finally:
        if fixtures is not None:
            (evidence / 'fixture-requests.json').write_text(json.dumps(fixtures.requests, indent=2) + '\n')
            (evidence / 'fixture-protocol-errors.json').write_text(json.dumps(fixtures.protocol_errors, indent=2) + '\n')


if __name__ == '__main__':
    raise SystemExit(main())
