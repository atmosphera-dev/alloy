# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import profile_site_data_whole as whole

HTTP, HTTPS, LOCAL = 'http://alpha.test:1/', 'https://alpha.test:2/', 'http://localhost:1/'


def everything(value, urls=(HTTP, HTTPS)):
    return {url:{writer:value for writer in whole.writers(url)} for url in urls}


def told(number, tag='tag', urls=(HTTP, HTTPS)):
    return {whole.ack_key(url.split('/')[2], writer, tag):dict(n=number, error='') for url in urls for writer in whole.writers(url)}


def failed(results):
    return [result['kind'] for result in results if not result['ok']]


# A page whose stores answer up to the step that is asked for, and no further.
STALLED = r'''
const stop=process.argv[1],heard=[],never=()=>new Promise(()=>{});
globalThis.location={protocol:'https:'};globalThis.self={addEventListener:(type,listener)=>heard.push(listener)};
const answer=(step,target,name)=>{if(stop!==step)setTimeout(()=>target[name]?.());return target};
const db={transaction:()=>{const tx={objectStore:()=>({put:()=>{const put=answer('transaction',{},'onsuccess');if(stop!=='transaction')answer('commit',tx,'oncomplete');return put}})};return tx},close(){}};
const bucket={indexedDB:{open:()=>answer('open the database',{result:db},'onsuccess')}};
Object.defineProperty(globalThis,'navigator',{value:{storageBuckets:{open:()=>stop==='open the bucket'?never():Promise.resolve(bucket)}}});
globalThis.fetch=()=>stop==='tell the server'?never():Promise.resolve({text:()=>''});
globalThis.document={};
'''
SHOW = r'''
helpers.set('worker',{postMessage:(message,[port])=>port.postMessage({[writerKey('worker-idb')]:'commit'})});
void writeOn('page-bucket','tag');
// The writer goes no further than its step, so whoever waits for that never takes an earlier one.
(async()=>{for(;;){const steps=await writerSteps(['page-bucket','page-idb','worker-idb']);
  if(steps['page-bucket']===stop){console.log(JSON.stringify(steps));process.exit()}
  await new Promise(resolve=>setTimeout(resolve,10))}})();
'''


class WholeSiteDataTest(unittest.TestCase):
    def test_a_writer_that_stands_still_names_its_step(self):
        for step in ('open the bucket', 'open the database', 'transaction', 'commit', 'tell the server'):
            shown = subprocess.run(['node', '-e', STALLED+whole.WRITERS+SHOW, step], capture_output=True, text=True, timeout=60)
            self.assertEqual({'page-bucket':step, 'page-idb':'not started', 'worker-idb':'commit'},
                             json.loads(shown.stdout or 'null'), shown.stderr)

    def test_an_answer_to_a_change_names_one_password(self):
        for before in whole.PASSWORDS:
            other = 3-before
            self.assertEqual([other], [opens for opens in range(4) if whole.change_agrees(whole.CHANGED, before, opens)])
            self.assertEqual([before], [opens for opens in range(4) if whole.change_agrees(whole.LOCKED_FIRST, before, opens)])
            # No other answer may come of a lock, whatever opens.
            self.assertFalse(any(whole.change_agrees(result, before, opens) for result in (1, 3, 4) for opens in range(4)))

    def test_the_passwords_are_those_of_the_consumer(self):
        source = (Path(whole.__file__).resolve().parents[1]/'src/brave/alloy/site_records/profile_api_consumer.cc').read_text()
        for password in whole.PASSWORDS.values():
            escaped = ''.join(chr(byte) if byte < 128 else f'\\x{byte:02x}' for byte in password.encode())
            self.assertIn(f'"{escaped}"', source)

    def test_writers_follow_the_context_and_its_security(self):
        self.assertNotIn('worker-local', whole.writers(HTTPS))
        self.assertIn('serviceworker-idb', whole.writers(HTTPS))
        self.assertIn('page-bucket', whole.writers(LOCAL))
        self.assertFalse({'page-bucket', 'tab-bucket', 'serviceworker-idb'} & set(whole.writers(HTTP)))
        self.assertEqual(['worker-header', 'worker-idb'], whole.writers(HTTPS, ('worker',)))

    def test_a_promise_allows_only_the_next_write(self):
        for found, ok in (('sdmark_tag_7', True), ('sdmark_tag_8', True), ('sdmark_tag_9', False),
                          ('sdmark_tag_6', False), ('sdmark_old_7', False), (None, False)):
            self.assertEqual(ok, whole.promised(found, 7, 'tag'), found)

    def test_a_late_store_may_be_older_but_never_foreign(self):
        for found, ok in (('sdmark_tag_1', True), ('sdmark_tag_8', True), ('sdmark_tag_9', False),
                          ('sdmark_old_3', True), ('sdmark_old_2', False), (None, False)):
            self.assertEqual(ok, whole.possible(found, 7, 'tag', 'sdmark_old_3'), found)
        self.assertTrue(whole.possible(None, 7, 'tag', None))

    def test_a_kill_excuses_only_stores_that_save_later(self):
        found, acks = everything('sdmark_tag_2'), told(5)
        self.assertEqual({'cookie', 'header', 'local', 'idb', 'bucket'},
                         {kind.split('-')[1] for kind in failed(whole.judge(1, 'case', [HTTPS], found, acks, 'tag'))})
        self.assertEqual({'idb', 'bucket'}, {kind.split('-')[1] for kind in
                         failed(whole.judge(1, 'case', [HTTPS], found, acks, 'tag', killed=True))})

    def test_part_of_a_site_is_neither_whole_nor_gone(self):
        urls, acks = [HTTP, HTTPS], told(5)
        check = lambda found: failed(whole.whole_or_gone(6, 'case', urls, found, acks, 'tag', None))
        self.assertEqual([], check(everything('sdmark_tag_5')))
        self.assertEqual([], check(everything(None)))
        self.assertNotEqual([], check(everything('sdmark_tag_5') | {HTTP:everything(None)[HTTP]}))
        cookie_left = everything(None)
        cookie_left[HTTPS]['page-cookie'] = 'sdmark_tag_5'
        self.assertEqual(['page-cookie'], check(cookie_left))

    def test_a_subdomain_belongs_to_the_record_of_its_site(self):
        self.assertEqual('epsilon.test', whole.site_of('https://shop.epsilon.test:2/'))
        self.assertEqual('localhost', whole.site_of(LOCAL))

    def test_damage_changes_cuts_or_removes_the_file(self):
        with tempfile.TemporaryDirectory() as directory:
            file = Path(directory)/'file'
            for way, left in (('changed', b'abbd'), ('cut', b'ab'), ('removed', None)):
                file.write_bytes(b'abcd')
                whole.damage(file, way)
                self.assertEqual(left, file.read_bytes() if file.exists() else None, way)

    def test_damage_to_everything_changes_each_file_and_bears_empty_ones(self):
        with tempfile.TemporaryDirectory() as root:
            files = [Path(root)/'root', Path(root)/'objects'/'one', Path(root)/'objects'/'empty']
            files[1].parent.mkdir()
            for file, body in zip(files, (b'abcd', b'efgh', b'')):
                file.write_bytes(body)
            whole.damage_all(Path(root))
            self.assertEqual([b'abbd', b'effh', b''], [file.read_bytes() for file in files])

    def test_each_hook_damages_its_own_profile_once(self):
        with tempfile.TemporaryDirectory() as root:
            files = [Path(root)/name/'file' for name in ('first', 'second')]
            for file in files:
                file.parent.mkdir()
                file.write_bytes(b'abcd')
            first, second = (whole.damage_after(20, file.parent) for file in files)
            first(19)
            self.assertEqual([b'abcd', b'abcd'], [file.read_bytes() for file in files])
            for number in (20, 21):
                first(number)
            self.assertEqual([b'abbd', b'abcd'], [file.read_bytes() for file in files])
            second(20)
            self.assertEqual([b'abbd', b'abbd'], [file.read_bytes() for file in files])

    def test_a_document_calls_only_the_hook_of_its_own_run(self):
        heard = []
        hooks = {'second': lambda number: heard.append(number)}
        self.assertIn("'/moving?run=first&n=8'", whole.moving_document(dict(run=['first'], n=['7']), hooks))
        self.assertEqual([], heard)
        self.assertIn("'/moving?run=second&n=1'", whole.moving_document(dict(run=['second']), hooks))
        self.assertEqual([0], heard)
        self.assertIn("moveOn('')", whole.moving_document(dict(run=['second'], n=[str(whole.MOVES)]), hooks))

    def test_one_damaged_file_costs_nothing_one_site_or_the_profile(self):
        page = lambda host, *values: dict(host=host, values=dict(enumerate(values)))
        refused = lambda *hosts: {'load-error':[dict(url=f'https://{host}:1/', code=whole.REFUSED) for host in hosts]}
        a, b = page('a.test', 'v', 'v'), page('b.test', 'v', 'v')
        listed = lambda *damaged: {'locked':[dict(result=0)], 'records':[dict(records=[
            dict(domain=domain, damaged=domain in damaged) for domain in ('a.test', 'b.test')])]}
        locked, lost = listed(), listed('a.test')
        for found, events, end in (
                ([a, b], locked, whole.FINE), ([b], lost | refused('a.test'), whole.SITE_LOST),
                ([page('a.test', 'v', 'error NotReadableError'), b], lost, whole.SITE_LOST),
                # A second tab can still have read everything before the damage was met.
                ([a, b], lost | refused('a.test'), whole.SITE_LOST),
                ([a, b], lost, 'the list names other damaged sites'),
                ([b], locked | refused('a.test'), 'the list names other damaged sites'),
                ([], {'refused':[{}]}, whole.PROFILE_REFUSED), ([b], {'closed':[dict(result=4)]}, whole.PROFILE_REFUSED),
                ([b], {'closed':[dict(result=1)]}, 'closed without a reason'),
                ([], listed('a.test', 'b.test') | refused('a.test', 'b.test'), 'several sites lost'),
                ([page('a.test', 'v', None), b], locked, 'empty store'),
                # The profile can close, a page can crash or a second site can be met after that.
                ([page('a.test', 'v', None), b], {'closed':[dict(result=4)]}, 'empty store'),
                ([page('a.test', 'v', None), b], locked | {'renderer-gone':[{}]}, 'empty store'),
                ([page('a.test', 'v', None)], listed('a.test', 'b.test') | refused('a.test', 'b.test'), 'empty store'), ([page('a.test', 'old', 'v'), b], locked, 'empty store'),
                ([b], locked, 'a page ended without a reason'),
                ([b], locked | {'load-error':[dict(url='https://a.test/', code=-2)]}, 'a page ended without a reason'),
                ([a, b], {'locked':[dict(result=5)]}, 'lock with an error'), ([a, b], {}, 'lock with an error'),
                ([a, b], locked | {'renderer-gone':[{}]}, 'a renderer was ended')):
            self.assertEqual(end, whole.each_file_end(found, ['a.test', 'b.test'], 'v', events), (found, events))

    def test_the_folder_of_a_site_has_most_of_its_files(self):
        self.assertEqual('records/x', whole.Whole.site_folder(['root', 'records/x/1', 'catalogue/2', 'records/x/3']))

    def test_an_empty_store_is_never_an_acceptable_outcome(self):
        for found, unlocked, end in ((['v', 'v'], {}, 'unharmed'), (['v', None], {}, 'empty'), ([None], {}, 'empty'),
                                     (['other'], {}, 'empty'), ([], {}, 'error'), (['error NotFoundError'], {}, 'error'),
                                     ([], None, 'locked out')):
            self.assertEqual(end, whole.outcome(found, 'v', dict(unlocked) | {'event':1} if unlocked is not None else None), found)

    def test_spread_covers_the_whole_list(self):
        self.assertEqual([1, 2], whole.spread([1, 2], 9))
        self.assertEqual([0, 25, 50, 75], whole.spread(list(range(100)), 4))


if __name__ == '__main__':
    unittest.main()
