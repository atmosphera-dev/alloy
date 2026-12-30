# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""A lane never reaches the host's own services, also not through the proxy."""
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

HARNESS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(HARNESS))
spec = importlib.util.spec_from_file_location('gate_network', HARNESS / 'network.py')
network = importlib.util.module_from_spec(spec)
spec.loader.exec_module(network)

LANES = [dict(n=1, name='observe', mode='observe', host='10.77.1.1', guest='10.77.1.2', veth='alh1', peer='alp1', port=18081),
         dict(n=2, name='enforce', mode='enforce', host='10.77.2.1', guest='10.77.2.2', veth='alh2', peer='alp2', port=18082)]
HOST = '10.4.20.10'
OTHER = '10.9.9.1'  # Another address of the host, on another interface.
OUTSIDE = '192.0.2.1'

# As root in a network namespace of its own, which stands for the host. A second one is the lane.
STAGE = r'''
import json, socket, subprocess, sys, threading
rules, lane = sys.argv[1], json.loads(sys.argv[2])
host, other, outside = sys.argv[3:]
run = lambda *args: subprocess.run(args, check=True)
inside = subprocess.Popen(['unshare', '--net', 'sh', '-c', 'echo; exec sleep 60'], stdout=subprocess.PIPE)
try:
    inside.stdout.readline()
    enter = ['nsenter', '-t', str(inside.pid), '-n']
    run('ip', 'link', 'set', 'lo', 'up')
    for name, address in (('eno1', host), ('eno2', other)):
        run('ip', 'link', 'add', name, 'type', 'dummy')
        run('ip', 'addr', 'add', address + '/24', 'dev', name)
        run('ip', 'link', 'set', name, 'up')
    run('ip', 'link', 'add', lane['veth'], 'type', 'veth', 'peer', 'name', lane['peer'])
    run('ip', 'link', 'set', lane['peer'], 'netns', str(inside.pid))
    run('ip', 'addr', 'add', lane['host'] + '/30', 'dev', lane['veth'])
    run('ip', 'link', 'set', lane['veth'], 'up')
    run(*enter, 'ip', 'addr', 'add', lane['guest'] + '/30', 'dev', lane['peer'])
    run(*enter, 'ip', 'link', 'set', lane['peer'], 'up')
    run(*enter, 'ip', 'route', 'add', 'default', 'via', lane['host'])
    run('sysctl', '-qw', 'net.ipv4.ip_forward=1')
    run('nft', '-f', rules)
    def answer(address, port, text):
        server = socket.create_server((address, port))
        def serve():
            while True:
                connection, _ = server.accept()
                connection.sendall(text); connection.close()
        threading.Thread(target=serve, daemon=True).start()
    answer(lane['host'], lane['port'], b'proxy')
    for port in (53, 80, 443):
        answer('0.0.0.0', port, b'host')
    ask = """import socket, sys
try:
    with socket.create_connection((sys.argv[1], int(sys.argv[2])), 2) as s: print(s.recv(9).decode())
except OSError: print('nothing')"""
    result = {}
    for address in (outside, host, other, lane['host']):
        for port in (53, 80, 443):
            result[f'{address}:{port}'] = subprocess.check_output(
                [*enter, sys.executable, '-c', ask, address, str(port)], text=True).strip()
    print(json.dumps(result))
finally:
    inside.kill(); inside.wait()
'''


def can_use_namespaces():
    return bool(shutil.which('nft')) and subprocess.run(
        ['sudo', '-n', 'unshare', '--net', 'true'], capture_output=True).returncode == 0


class GateRules(unittest.TestCase):
    def rules(self):
        with patch.object(network, 'LANES', LANES):
            return network.gate_rules(HOST)

    def test_the_redirect_leaves_out_what_the_seal_holds_back(self):
        rules = self.rules()
        redirect, = [row for row in rules if ' redirect to ' in row]
        self.assertIn('iifname "alh1"', redirect)
        self.assertIn(f'ip daddr != {{10.77.0.0/16,{HOST}}}', redirect)
        self.assertIn('fib daddr type != local', redirect)
        observe = rules[rules.index('chain lane_1 {'):rules.index('chain lane_2 {')]
        seals = [i for i, row in enumerate(observe) if 'host-seal' in row]
        self.assertEqual(len(seals), 2)
        self.assertIn(f'ip daddr {{10.77.0.0/16,{HOST}}}', observe[seals[0]])
        self.assertIn('fib daddr type local', observe[seals[1]])
        # The kiwix and the lane's own resolver come before the seal, the rest after it.
        for allowed in ('kiwix', 'lane-dns'):
            self.assertTrue(all(i < seals[0] for i, row in enumerate(observe) if allowed in row))
        self.assertGreater(next(i for i, row in enumerate(observe) if 'outside' in row), seals[1])

    @unittest.skipUnless(can_use_namespaces(), 'needs nft and network namespaces')
    def test_connections_from_the_lane_end_where_they_should(self):
        with tempfile.TemporaryDirectory() as scratch:
            path = Path(scratch) / 'gate.nft'
            path.write_text('\n'.join(self.rules()) + '\n')
            result = subprocess.run(['sudo', '-n', 'unshare', '--net', sys.executable, '-c', STAGE, str(path),
                                     json.dumps(LANES[0]), HOST, OTHER, OUTSIDE],
                                    capture_output=True, text=True, timeout=120)
        self.assertEqual(result.returncode, 0, result.stderr)
        answers = json.loads(result.stdout)
        expected = {f'{address}:{port}': 'nothing' for address in (OUTSIDE, HOST, OTHER, '10.77.1.1')
                    for port in (53, 80, 443)}
        expected |= {f'{OUTSIDE}:80': 'proxy', f'{OUTSIDE}:443': 'proxy', '10.77.1.1:53': 'host'}
        self.assertEqual(answers, expected)


if __name__ == '__main__':
    unittest.main()
