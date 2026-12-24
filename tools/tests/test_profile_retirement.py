# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Receipt-helper checks; native DoClose coverage lives in the SDK probes."""
from pathlib import Path
import subprocess
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from profile_retirement import HELPERS


class RetirementReceipts(unittest.TestCase):
    def run_driver(self, source):
        result = subprocess.run(
            ['node', '--input-type=module', '-e',
             "import assert from 'node:assert/strict';\n"
             "function check(ok,message){assert.ok(ok,message)}\n" + HELPERS + source],
            capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_native_close_identity_and_order_are_required(self):
        self.run_driver(r'''
const closed={event:'browser-closed',id:7},done={event:'deletion-result'};
const completion=e=>e.event==='deletion-result';
checkRetirementClosed([closed,done],[{id:7}],completion,[{id:8}]);
for(const receipts of [[done], [done,closed], [{...closed,id:9},done], [closed],
    [closed,{event:'browser-closed',id:8},done]]){
  assert.throws(()=>checkRetirementClosed(receipts,[{id:7}],completion,[{id:8}]));
}
assert.throws(()=>checkRetirementClosed([closed,done],[{id:7},{id:8}],completion));
checkRetirementClosed([closed,{...closed,id:8},done],[{id:7},{id:8}],completion);
''')

    def test_veto_requires_matching_command_and_original_live_document(self):
        self.run_driver(r'''
const socket={},veto={event:'close-vetoed',id:7,sequence:3};
let receipts=[veto],document='original';
async function value(c,expression){
  assert.equal(c,socket);
  return expression.includes('=')?'original':document;
}
async function command(c,name){
  assert.equal(c,socket);assert.equal(name,'close-control');return 3;
}
async function events(){return receipts}
async function until(observe,message){const result=await observe();check(result,message);return result}
assert.deepEqual(await proveCloseVeto(socket,command,events),{...veto,document:'original'});
for(const invalid of [[],[{...veto,sequence:2}],[{...veto,id:0}],
    [veto,{event:'browser-closed',id:7}]]){
  receipts=invalid;
  await assert.rejects(()=>proveCloseVeto(socket,command,events));
}
receipts=[veto];document='replacement';
await assert.rejects(()=>proveCloseVeto(socket,command,events),/original document lost/);
''')


if __name__ == '__main__':
    unittest.main()
