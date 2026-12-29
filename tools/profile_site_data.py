# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Site data of encrypted profiles: restart, lock, quit, kill, deletion and plaintext scan.

Runs inside profile_encrypted.py's isolated namespace. Every case is recorded and
the run fails at the end, so one missing store does not hide the others.
"""
import base64
import hashlib
import http.server
import json
import os
from pathlib import Path
import signal
import socket
import ssl
import subprocess
import threading
import time
from urllib.parse import parse_qs, urlsplit
from urllib.request import urlopen

import profile_system_cache as system_cache
from profile_probe import CDP_HELPERS
from workspace import temp_path, workspace_path

REPO = Path(__file__).resolve().parents[1]
W = workspace_path(REPO)
# Five registrable domains (one below a private suffix, one below a two-label
# suffix, one reached through a subdomain) and two hosts without one.
HOSTS = ('alpha.test', 'beta.test', 'gamma.co.uk', 'delta.herokuapp.com', 'shop.epsilon.test',
         'localhost', '127.0.0.1')
# Only ever embedded in another site's page.
EMBEDDED = 'embedded.test'
# Every name and value the pages store starts with this, so one search finds all.
MARK = 'sdmark'
KINDS = ('cookie', 'httponly', 'domain', 'partitioned', 'local', 'idb', 'blob', 'bucket', 'worker',
         'serviceworker')
# The kinds that site records keep so far. Each store adds its kinds here when it
# moves into the records; until then its data must be gone once the profile closed.
KEPT = ('cookie', 'httponly', 'domain', 'partitioned', 'local', 'idb', 'blob', 'bucket', 'worker', 'serviceworker')
SQLITE_MAGIC = b'SQLite format 3\x00'
LEVELDB_TABLE_MAGIC = bytes.fromhex('57fb808b247547db')

PAGE_HELPERS = r'''
const scheme=location.protocol.slice(0,-1),host=location.hostname;
const secure=self.isSecureContext;
const name=kind=>'sdmark_'+kind+'_'+scheme;
function openDb(create,name='sdmark_db'){return new Promise((resolve,reject)=>{
  const request=indexedDB.open(name,1);
  request.onupgradeneeded=()=>{
    if(!create){request.transaction.abort();return}
    const store=request.result.createObjectStore('sdmark_store',{keyPath:'id'});
    store.createIndex('sdmark_index','tag')};
  request.onsuccess=()=>resolve(request.result);request.onerror=()=>reject(request.error)})}
async function putRecord(value,durability,name){
  const db=await openDb(true,name);
  await new Promise((resolve,reject)=>{
    const tx=db.transaction('sdmark_store','readwrite',{durability});
    tx.objectStore('sdmark_store').put({id:1,tag:'sdmark_tag',text:value,
      blob:new Blob([value.repeat(4000)],{type:'text/plain'})});
    tx.oncomplete=resolve;tx.onerror=tx.onabort=()=>reject(tx.error)});
  db.close()}
// The same script is the dedicated worker and the service worker of the site.
self.onmessage=event=>{if(!event.ports[0])return;const [value,name]=event.data;
  const done=putRecord(value,'relaxed',name).then(()=>'ok',String).then(answer=>event.ports[0].postMessage(answer));
  event.waitUntil?.(done)};
function ask(target,value,name){return new Promise((resolve,reject)=>{const channel=new MessageChannel();
  channel.port1.onmessage=event=>event.data==='ok'?resolve():reject(Error(event.data));
  target.postMessage([value,name],[channel.port2])})}
async function seedWorkers(value){
  const worker=new Worker('/helpers.js');await ask(worker,value,'sdmark_worker');worker.terminate();
  if(!secure)return;
  await navigator.serviceWorker.register('/helpers.js');
  await ask((await navigator.serviceWorker.ready).active,value,'sdmark_serviceworker')}
async function readText(name){
  if(!(await indexedDB.databases()).some(db=>db.name===name))return null;
  const db=await openDb(false,name);
  const record=await new Promise((resolve,reject)=>{
    const request=db.transaction('sdmark_store').objectStore('sdmark_store').get(1);
    request.onsuccess=()=>resolve(request.result??null);request.onerror=()=>reject(request.error)});
  db.close();return record?.text??null}
// One tab holds a database open while another one asks for a newer version.
function hold(){return new Promise((resolve,reject)=>{const request=indexedDB.open('sdmark_upgrade',1);
  request.onupgradeneeded=()=>request.result.createObjectStore('sdmark_first');request.onerror=()=>reject(request.error);
  request.onsuccess=()=>{window.asked=0;request.result.onversionchange=()=>{++window.asked;request.result.close()};resolve(1)}})}
function upgrade(){return new Promise((resolve,reject)=>{const request=indexedDB.open('sdmark_upgrade',2);
  request.onupgradeneeded=()=>request.result.createObjectStore('sdmark_second');request.onerror=()=>reject(request.error);
  request.onsuccess=()=>{const stores=[...request.result.objectStoreNames];request.result.close();resolve(stores.length)}})}
async function upgraded(){return(await indexedDB.databases()).find(db=>db.name==='sdmark_upgrade')?.version??null}
// One named bucket per page. Its name allows no dots, so they are two dashes.
const bucketName=()=>('sdmark_bucket_'+scheme+'_'+host).replaceAll('.','--');
async function seedBucket(){
  if(secure)await navigator.storageBuckets.open(bucketName(),{expires:Date.now()+86400000})}
async function readBucket(){
  if(!secure)return null;
  const names=await navigator.storageBuckets.keys();if(!names.length)return null;
  const bucket=await navigator.storageBuckets.open(names[0]),left=await bucket.expires()-Date.now();
  if(names.length>1||!(left>0&&left<=86400000))return'wrong:'+names.join()+':'+left;
  return names[0].replaceAll('--','.')}
// More than one site may use on any machine, without that much memory: the same
// 16 MB again and again. Refused before anything of it is written.
async function overLimit(){
  const part=new Blob([new Uint8Array(2**24)]),db=await openDb(true);
  const error=await new Promise(resolve=>{const tx=db.transaction('sdmark_store','readwrite');
    tx.objectStore('sdmark_store').put({id:2,tag:'sdmark_large',blob:new Blob(Array(1024).fill(part))});
    tx.oncomplete=()=>resolve('stored');tx.onabort=()=>resolve(tx.error?.name)});
  db.close();return error}
async function seed(tag){
  const value='sdmark_'+tag+'_'+scheme+'_'+host;
  await(await fetch('/set?value='+encodeURIComponent(value)+'&scheme='+scheme)).text();
  document.cookie=name('cookie')+'='+value+'; Path=/; Max-Age=86400; SameSite=Lax';
  document.cookie=name('session')+'='+value+'; Path=/; SameSite=Lax';
  localStorage.setItem(name('local'),value);sessionStorage.setItem(name('sessionstorage'),value);
  await putRecord(value,'relaxed');await seedBucket();await seedWorkers(value);return value}
// A page, a worker and their requests that go on setting data until they are ended.
// Each writer waits for its own last write, so slow storage slows it down instead of
// piling up work that keeps the page from doing anything else.
async function write(){
  const keep=async work=>{for(;;){await work().catch(()=>{});await new Promise(r=>setTimeout(r,10))}};
  const worker=new Worker('/worker.js');
  await new Promise((resolve,reject)=>{worker.onmessage=resolve;worker.onerror=()=>reject(Error('worker'))});
  keep(async()=>{localStorage.setItem(name('local'),'sdmark_late');
    document.cookie=name('cookie')+'=sdmark_late; Path=/; Max-Age=86400'});
  keep(()=>putRecord('sdmark_late','relaxed'));
  keep(async()=>navigator.storageBuckets?.open('sdmark_late'));
  keep(async()=>(await fetch('/set?value=sdmark_late&scheme='+scheme)).text());
  while(!document.cookie.includes('sdmark_late'))await new Promise(r=>setTimeout(r,10));
  return true}
// A frame of another site, with its own persistent cookies. Reports what it can read.
async function embedded(set){
  const frame=document.createElement('iframe');
  frame.src=location.protocol+'//EMBEDDED_HOST:'+location.port+'/frame'+(set?'?set':'');
  const answer=new Promise(resolve=>addEventListener('message',event=>resolve(event.data),{once:true}));
  document.body.append(frame);const cookies=await answer;frame.remove();return cookies}
// localStorage of a frame of another site, before and after it sets a value.
async function embeddedLocal(){
  const frame=document.createElement('iframe');
  frame.src=location.protocol+'//EMBEDDED_HOST:'+location.port+'/local-frame';
  const answer=new Promise(resolve=>addEventListener('message',event=>resolve(event.data),{once:true}));
  document.body.append(frame);const values=await answer;frame.remove();return values}
// What another tab of this site hears of the next change.
function hear(){window.heard=new Promise(resolve=>addEventListener('storage',
  event=>resolve([event.key,event.newValue]),{once:true}));return true}
async function read(){
  const cookies=Object.fromEntries((await(await fetch('/echo',{cache:'no-store'})).json()).map(c=>c.split('=')));
  const result={value:null};
  for(const kind of ['cookie','httponly','domain','partitioned','session'])result[kind]=cookies[name(kind)]??null;
  result.scriptSeesHttpOnly=document.cookie.includes(name('httponly'));
  result.local=localStorage.getItem(name('local'));result.sessionstorage=sessionStorage.getItem(name('sessionstorage'));
  result.bucket=await readBucket();result.worker=await readText('sdmark_worker');
  result.serviceworker=await readText('sdmark_serviceworker');result.idb=null;result.blob=null;
  if((await indexedDB.databases()).some(db=>db.name==='sdmark_db')){
    const db=await openDb(false);
    const record=await new Promise((resolve,reject)=>{
      const request=db.transaction('sdmark_store').objectStore('sdmark_store').index('sdmark_index').get('sdmark_tag');
      request.onsuccess=()=>resolve(request.result??null);request.onerror=()=>reject(request.error)});
    if(record){result.idb=record.text;const text=await record.blob.text();
      result.blob=text===record.text.repeat(4000)?record.text:'corrupt:'+text.length}
    db.close()}
  return result}
'''

DRIVE = r'''
import {readFile,readdir,readlink} from 'node:fs/promises';
const [port,eventLog,input]=process.argv.slice(1);
const {urls,steps}=JSON.parse(input);
''' + CDP_HELPERS + r'''
const output={},sockets=new Map();let serial=0,suffix='';
async function events(){return(await readFile(eventLog,'utf8')).split('\n')
  .filter(s=>s.startsWith('ENCRYPTED_EVENT ')).map(s=>JSON.parse(s.slice(16)))}
async function open(suffix,wanted=urls){
  for(const url of wanted){
    const target=await until(async()=>(await pageTargets()).find(t=>t.url===url+suffix),'page '+url+suffix);
    const c=await connect(target);sockets.set(url+suffix,c);
    await until(async()=>await value(c,"document.readyState==='complete'&&typeof seed==='function'"),'document '+url+suffix)}}
const page=(url,suffix='')=>sockets.get(url+suffix);
// The last site stays when the first one is deleted.
async function command(name){const c=page(urls.at(-1),suffix);
  try{await value(c,'document.title='+JSON.stringify('ALLOY_ENCRYPTED:'+(++serial)+':'+name)+';true')}
  catch(error){if(!error.cdpTerminal)throw error}}
async function each(suffix,expression,wanted=urls){
  return Object.fromEntries(await Promise.all(wanted.map(async url=>[url,await value(page(url,suffix),expression)])))}
// Deleting many sites below busy writers takes as long as the machine needs. The limit
// only ends a run that hangs.
async function waitEvent(name){
  for(let n=0;n<3000;n++){
    const failure=(await readFile(eventLog,'utf8')).split('\n').find(line=>line.startsWith('ENCRYPTED_FAIL'));
    if(failure)throw Error(failure);
    if((await events()).some(e=>e.event===name))return;await sleep(100)}
  throw Error('native event '+name)}
// A renamed child shows its arguments as one text, and this script names the type too.
// Another browser on this machine lives outside of this run's network namespace.
async function networkProcesses(){const found=[],space=pid=>readlink('/proc/'+pid+'/ns/net').catch(()=>''),ours=await space('self');
  for(const pid of (await readdir('/proc')).filter(name=>/^\d+$/.test(name)&&+name!==process.pid)){
    const command=await readFile('/proc/'+pid+'/cmdline','utf8').catch(()=>'');
    if(command.split(/[\0 ]/).includes('--utility-sub-type=network.mojom.NetworkService')&&await space(pid)===ours)found.push(+pid)}
  return found}
// Its successor must exist before a page can load anything again.
async function endNetworkProcess(){
  const before=await networkProcesses();if(before.length!==1)throw Error('one network process, not '+before.length);
  process.kill(before[0],'SIGKILL');
  await until(async()=>(await networkProcesses()).some(pid=>pid!==before[0]),'new network process')}
// Steps of profile_site_data_whole.py.
const EXTRA_STEPS={/*EXTRA_STEPS*/};
for(const [step,argument,label,wanted] of steps){
  if(EXTRA_STEPS[step]){const found=await EXTRA_STEPS[step](argument,label,wanted);if(label)output[label]=found;continue}
  // Shown with the error when a step does not finish.
  console.error('STEP '+step+' '+(label??argument??''));
  if(step==='open')await open(argument,label?[urls[0]]:urls);
  else if(step==='seed')output[label]=await each(suffix,`seed(${JSON.stringify(argument)})`);
  else if(step==='read')output[label]=await each(argument,'read()',argument==='?second-context'||argument==='?other-profile'?[urls[0]]:urls);
  else if(step==='seed-one')output[label]=await each('?other-profile',`seed(${JSON.stringify(argument)})`,[urls[0]]);
  else if(step==='expires')output[label]=Object.fromEntries(await Promise.all(urls.map(async url=>[url,
    (await page(url,suffix).send('Network.getCookies',{urls:[url]})).cookies.filter(c=>c.name.startsWith('sdmark_'))
      .map(c=>[c.name,c.session?null:Math.round(c.expires),c.httpOnly,c.partitionKey??null]).sort()])));
  else if(step==='writer'){await each(suffix,'write()',argument==='all'?urls:[urls[0]]);
    if(sockets.has(urls[0]+'?second-context'))await value(page(urls[0],'?second-context'),'write()')}
  else if(step==='embedded-local')output[label]=await value(page(urls.at(-7),suffix),'embeddedLocal()');
  else if(step==='storage-event'){
    await value(page(urls[0],argument),'hear()');
    await value(page(urls[0],suffix),"localStorage.setItem(name('local'),'sdmark_event');true");
    output[label]=await value(page(urls[0],argument),'heard')}
  // The value is set in the same turn of the script that ends the profile.
  else if(step==='set-and-end'){
    await each(suffix,"localStorage.setItem(name('local'),'sdmark_last_'+scheme+'_'+host);true",urls.slice(0,-1));
    const c=page(urls.at(-1),suffix);
    try{await value(c,"localStorage.setItem(name('local'),'sdmark_last_'+scheme+'_'+host);document.title="+
      JSON.stringify('ALLOY_ENCRYPTED:'+(++serial)+':'+argument)+';true')}
    catch(error){if(!error.cdpTerminal)throw error}
    if(label)await waitEvent(label)}
  else if(step==='embedded')output[label]=await value(page(urls.at(-7),suffix),`embedded(${argument==='set'})`);
  else if(step==='end-network')await endNetworkProcess();
  else if(step==='commit')output[label]=await value(page(urls[0],suffix),
    `putRecord('sdmark_'+${JSON.stringify(argument)},'relaxed').then(()=>'sdmark_'+${JSON.stringify(argument)})`);
  else if(step==='limit')output[label]=await value(page(urls.find(url=>url.startsWith('https:'))),'overLimit()');
  else if(step==='versionchange'){await value(page(urls[0],'?second-context'),'hold()');
    output[label]=[await value(page(urls[0]),'upgrade()'),await value(page(urls[0],'?second-context'),'window.asked')]}
  else if(step==='upgraded')output[label]=await value(page(urls[0]),'upgraded()');
  else if(step==='relock'){await command('relock');await waitEvent('relock-locked');sockets.clear();
    suffix='?relocked';await open(suffix)}
  else if(step==='command'){await command(argument);if(label)await waitEvent(label)}
  else throw Error('unknown step '+step)}
for(const c of sockets.values())c.ws.close();
console.log(JSON.stringify(output));
'''


class SiteHandler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        url = urlsplit(self.path)
        kind, body, cookies = 'text/html', b'<!doctype html><script src="/helpers.js"></script>', []
        if url.path == '/helpers.js':
            kind, body = 'text/javascript', PAGE_HELPERS.replace('EMBEDDED_HOST', EMBEDDED).encode()
        elif url.path == '/frame':
            body = b'''<!doctype html><script>(async()=>{const scheme=location.protocol.slice(0,-1);
              if(location.search==='?set')await(await fetch('/set?value=sdmark_embedded&scheme='+scheme)).text();
              const cookies=await(await fetch('/echo',{cache:'no-store'})).json();
              parent.postMessage(cookies.map(c=>c.split('=')[0]).sort(),'*')})()</script>'''
        elif url.path == '/local-frame':
            body = b'''<!doctype html><script>const before=localStorage.getItem('sdmark_local');
              localStorage.setItem('sdmark_local','sdmark_embedded');
              parent.postMessage([before,localStorage.getItem('sdmark_local')],'*')</script>'''
        elif url.path == '/worker.js':
            kind = 'text/javascript'
            body = (b"(async()=>{for(let i=0;;i++){await(await fetch('/set?value=sdmark_late&scheme='"
                    b"+location.protocol.slice(0,-1))).text();if(!i)postMessage(1)}})().catch(()=>{});")
        elif url.path == '/echo':
            kind = 'application/json'
            body = json.dumps([c for c in self.headers.get('Cookie', '').split('; ') if '=' in c]).encode()
        elif url.path == '/set':
            query = parse_qs(url.query)
            value, scheme = query['value'][0], query['scheme'][0]
            host = self.headers['Host'].rsplit(':', 1)[0]
            cookies.append(f'{MARK}_httponly_{scheme}={value}; Path=/; Max-Age=86400; HttpOnly; SameSite=Lax')
            if host == 'shop.epsilon.test':
                cookies.append(f'{MARK}_domain_{scheme}={value}; Path=/; Domain=epsilon.test; Max-Age=86400; SameSite=Lax')
            if scheme == 'https':
                cookies.append(f'{MARK}_partitioned_{scheme}={value}; Path=/; Max-Age=86400; Secure; SameSite=None; Partitioned')
        self.send_response(200)
        for cookie in cookies:
            self.send_header('Set-Cookie', cookie)
        self.send_header('Content-Type', kind)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        self.wfile.write(body)


def applies(kind, url):
    """Which kinds of data a page can hold at all."""
    parts = urlsplit(url)
    if kind == 'domain':
        return parts.hostname == 'shop.epsilon.test'
    if kind in ('bucket', 'serviceworker'):
        # Both need a secure context.
        return parts.scheme == 'https' or parts.hostname in ('localhost', '127.0.0.1')
    return kind != 'partitioned' or parts.scheme == 'https'


def compare(row, label, expected, found, kinds=KINDS):
    """One result per page and kind; expected maps url to one value, or to a value per kind."""
    results = []
    for url, wanted in expected.items():
        for kind in (kind for kind in kinds if applies(kind, url)):
            value = wanted[kind] if isinstance(wanted, dict) else wanted
            if kind == 'bucket' and value is not None:
                value = '{}_bucket_{}_{}'.format(MARK, *urlsplit(url)[:2]).rsplit(':', 1)[0]
            results.append(dict(row=row, case=label, url=url, kind=kind, ok=found[url][kind] == value,
                                expected=value, found=found[url][kind]))
    return results


def kept(values):
    """What is expected after the profile was closed: only the kinds in KEPT remain."""
    return {url:{kind:(value[kind] if isinstance(value, dict) else value) if kind in KEPT else None for kind in KINDS}
            for url, value in values.items()}


def last(values):
    """The same values, with localStorage as each page set it in the turn that ended the profile."""
    return {url:{kind:f'{MARK}_last_{urlsplit(url).scheme}_{urlsplit(url).hostname}' if kind == 'local' else value
                 for kind in KINDS} for url, value in values.items()}


def plaintext_matches(root, words):
    """Files holding a word as UTF-8 or UTF-16, or a native database file."""
    needles = [(word, form) for word in words
               for form in (word.encode(), word.encode('utf-16-le'), word.encode('utf-16-be'))]
    matches = []
    for path in sorted(p for p in Path(root).rglob('*') if p.is_file() and not p.is_symlink()):
        data = path.read_bytes().lower()
        name = str(path.relative_to(root))
        matches += [dict(file=name, word=word) for word, form in needles
                    if form in data or word in name.lower()]
        if data.startswith(SQLITE_MAGIC.lower()) or data.endswith(LEVELDB_TABLE_MAGIC.lower()):
            matches.append(dict(file=name, word='native database'))
    return matches


def summarize(results):
    """Count each row and case as passed/total for the receipt and the console."""
    table = {}
    for result in results:
        entry = table.setdefault((result['row'], result['case'], result['kind']), [0, 0])
        entry[0] += result['ok']
        entry[1] += 1
    return [dict(row=row, case=case, kind=kind, passed=passed, total=total)
            for (row, case, kind), (passed, total) in table.items()]


def fixture(evidence, handler=SiteHandler):
    """Loopback http and https origins that keep their ports through every restart."""
    cert, key = evidence/'site-data-cert.pem', evidence/'site-data-key.pem'
    with (evidence/'site-data-cert.log').open('x') as log:
        subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-sha256', '-days', '1',
            '-subj', '/CN=alpha.test', '-keyout', str(key), '-out', str(cert)],
            stdout=log, stderr=subprocess.STDOUT, check=True, timeout=30)
    public = subprocess.check_output(['openssl', 'x509', '-in', str(cert), '-pubkey', '-noout'], timeout=10)
    spki = subprocess.run(['openssl', 'pkey', '-pubin', '-outform', 'DER'], input=public,
                          capture_output=True, check=True, timeout=10).stdout
    servers = [http.server.ThreadingHTTPServer(('127.0.0.1', 0), handler) for _ in range(2)]
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(cert, key)
    servers[1].socket = tls.wrap_socket(servers[1].socket, server_side=True)
    for server in servers:
        threading.Thread(target=server.serve_forever, daemon=True).start()
    urls = [f'{scheme}://{host}:{server.server_port}/' for scheme, server in zip(('http', 'https'), servers)
            for host in HOSTS]
    return servers, urls, base64.b64encode(hashlib.sha256(spki).digest()).decode('ascii')


def run_phase(out, evidence, name, phase, profile, urls, trusted_key, steps, other=None, kill=False, extra_steps='',
              hosts=(), env=()):
    """One cold browser process; returns what the driver read."""
    root = evidence/('data-'+name)
    root.mkdir()
    owned = {key:root/key for key in ('home', 'cache', 'config', 'data', 'runtime')}
    for path in owned.values():
        path.mkdir(mode=0o700)
    xdg_cache = system_cache.create(root)
    with socket.socket() as reserve:
        reserve.bind(('127.0.0.1', 0))
        port = reserve.getsockname()[1]
    argv = ['xvfb-run', '-a', '-s', '-screen 0 1280x720x24', str(out/'alloy_encrypted_context_consumer'),
        '--alloy-no-disk', '--off-screen-rendering-enabled', '--ozone-platform=x11', '--disable-gpu',
        '--ignore-certificate-errors-spki-list='+trusted_key, '--remote-debugging-port='+str(port),
        '--host-resolver-rules='+', '.join(f'MAP {host} 127.0.0.1' for host in (*HOSTS[:5], EMBEDDED, *hosts))]
    more, env = env, dict(os.environ, TMPDIR=str(temp_path(W)), HOME=str(owned['home']), XDG_CACHE_HOME=str(xdg_cache),
        XDG_CONFIG_HOME=str(owned['config']), XDG_DATA_HOME=str(owned['data']),
        XDG_RUNTIME_DIR=str(owned['runtime']), ALLOY_ENCRYPTED_PHASE=phase, ALLOY_ENCRYPTED_PATH=str(profile),
        ALLOY_ENCRYPTED_FIRST=urls[0], ALLOY_ENCRYPTED_SECOND=urls[1], ALLOY_ENCRYPTED_URLS='\n'.join(urls))
    env.update(more)
    if other:
        env['ALLOY_ENCRYPTED_OTHER'] = str(other)
    found = {}
    with (root/'stdio.log').open('x') as log:
        process = subprocess.Popen(argv, cwd=out, env=env, stdout=log, stderr=subprocess.STDOUT,
                                   start_new_session=True)
        try:
            if steps:
                deadline = time.monotonic()+90
                while True:
                    assert process.poll() is None, 'browser exited before DevTools: '+name
                    try:
                        with urlopen(f'http://127.0.0.1:{port}/json/version', timeout=1) as response:
                            if json.load(response).get('webSocketDebuggerUrl'):
                                break
                    except OSError:
                        pass
                    assert time.monotonic() < deadline, 'DevTools readiness: '+name
                    time.sleep(.05)
                driver = subprocess.run(['node', '--input-type=module', '-e',
                    DRIVE.replace('/*EXTRA_STEPS*/', extra_steps), str(port),
                    str(root/'stdio.log'), json.dumps(dict(urls=urls, steps=steps))],
                    capture_output=True, text=True, timeout=600)
                (root/'driver.stdout').write_text(driver.stdout)
                (root/'driver.stderr').write_text(driver.stderr)
                assert driver.returncode == 0, name+': '+driver.stderr
                found = json.loads(driver.stdout)
            if kill:
                os.killpg(process.pid, signal.SIGKILL)
                process.wait(timeout=30)
            else:
                assert process.wait(timeout=90) == 0, 'browser exit: '+name
        finally:
            if process.poll() is None:
                os.killpg(process.pid, signal.SIGKILL)
                process.wait(timeout=30)
    system_cache.check(xdg_cache)
    if not kill:
        assert 'PASS encrypted-context-consumer' in (root/'stdio.log').read_text(), 'consumer receipt: '+name
    return found, [root/key for key in owned]


def same(urls, tag):
    return {url:f'{MARK}_{tag}_{urlsplit(url).scheme}_{urlsplit(url).hostname}' for url in urls}


def run(out, evidence, profile_hashes):
    """Run every site-data case and return the failed ones."""
    servers, urls, trusted_key = fixture(evidence)
    profile, other = evidence/'site-data-profile', evidence/'site-data-other-profile'
    results, roots = [], []

    def phase(name, mode, steps, **options):
        found, used = run_phase(out, evidence, name, mode, profile, urls, trusted_key, steps, **options)
        roots.extend(used)
        print('PHASE site-data-'+name, flush=True)
        return found

    def boolean(row, case, kind, ok, found=None):
        results.append(dict(row=row, case=case, url='', kind=kind, ok=ok, expected=True, found=found))

    none, first = {url:None for url in urls}, {urls[0]:None}
    try:
        got = phase('create', 'data-create', [['open', ''], ['open', '?other-profile', 'one'],
            ['seed', 'one', 'seeded'], ['read', '', 'live'], ['expires', '', 'expires'],
            ['embedded', 'set', 'embedded'],
            ['command', 'second-context'], ['open', '?second-context', 'one'], ['read', '?second-context', 'shared'], ['versionchange', '', 'versionchange'],
            ['limit', '', 'limit'], ['read', '?other-profile', 'separate'], ['seed-one', 'other', 'other'], ['read', '', 'after-other'],
            ['embedded-local', '', 'embedded-local'], ['storage-event', '?second-context', 'event'],
            ['set-and-end', 'quit', 'quit']], other=other)
        expires = got['expires']
        boolean(0, 'control: an embedded site has cookies', 'cookies',
                got['embedded'] == [MARK+'_partitioned_https'], got['embedded'])
        results += compare(0, 'control: same process', same(urls, 'one'), got['live'], (*KINDS, 'session', 'sessionstorage'))
        boolean(0, 'control: same process', 'script cannot see HttpOnly',
                not any(page['scriptSeesHttpOnly'] for page in got['live'].values()))
        results += compare(7, 'second context shares', {urls[0]:same(urls, 'one')[urls[0]]}, got['shared'])
        boolean(8, 'a write over the limit of a site is refused', 'idb', got['limit'] == 'QuotaExceededError', got['limit'])
        boolean(7, 'one tab upgrades a database that another holds', 'idb', got['versionchange'] == [2, 1], got['versionchange'])
        results += compare(7, 'second profile starts empty', first, got['separate'])
        results += compare(7, 'second profile leaves the first alone', same(urls, 'one'), got['after-other'])
        boolean(7, 'another tab hears of a change', 'local',
                got['event'] == [f'{MARK}_local_http', f'{MARK}_event'], got['event'])
        boolean(7, 'another tab has its own session', 'sessionstorage',
                got['shared'][urls[0]]['sessionstorage'] is None, got['shared'][urls[0]]['sessionstorage'])
        boolean(0, 'control: an embedded site has localStorage', 'local',
                got['embedded-local'] == [None, MARK+'_embedded'], got['embedded-local'])
        # Refused credentials must neither read nor recreate anything.
        before = profile_hashes(profile)
        for refused in ('locked', 'wrong'):
            phase(refused, refused, None)
            boolean(4, refused+' profile unchanged', 'files', profile_hashes(profile) == before)
        got = phase('restart', 'data-open', [['open', ''], ['open', '?other-profile', 'one'], ['read', '', 'restarted'], ['upgraded', '', 'upgraded'],
            ['expires', '', 'expires'], ['embedded', 'read', 'embedded'], ['read', '?other-profile', 'other'],
            ['embedded-local', '', 'embedded-local'], ['seed', 'two', 'seeded'],
            ['end-network'], ['read', '', 'new-network-process'], ['relock'],
            ['read', '?relocked', 'relocked'], ['seed', 'three', 'reseeded'], ['set-and-end', 'finish', 'locked']], other=other)
        results += compare(1, 'quit, new process, unlock', kept(last(same(urls, 'one'))), got['restarted'])
        boolean(8, 'embedded cookies stay in memory', 'cookies', got['embedded'] == [], got['embedded'])
        boolean(1, 'upgraded version after a restart', 'idb', got['upgraded'] == 2, got['upgraded'])
        boolean(8, 'embedded localStorage stays in memory', 'local',
                got['embedded-local'] == [None, MARK+'_embedded'], got['embedded-local'])
        results += compare(1, 'not restored after a restart', none, got['restarted'], ('session', 'sessionstorage'))
        for url in urls:
            lasting = [c for c in expires[url] if c[1] is not None] if 'cookie' in KEPT else []
            results.append(dict(row=1, case='quit, new process, unlock', url=url, kind='cookie expiry and flags',
                                ok=got['expires'][url] == lasting, expected=lasting, found=got['expires'][url]))
        results += compare(7, 'second profile after a restart', kept({urls[0]:same(urls, 'other')[urls[0]]}), got['other'])
        results += compare(3, 'network process ended', same(urls, 'two'), got['new-network-process'])
        results += compare(2, 'lock and unlock in one process', kept(same(urls, 'two')), got['relocked'])
        got = phase('kill', 'data-open', [['open', ''], ['read', '', 'locked-exit'], ['seed', 'four', 'seeded'],
            ['commit', 'killed', 'commit']], kill=True)
        results += compare(1, 'explicit lock, quit, new process', kept(last(same(urls, 'three'))), got['locked-exit'])
        got = phase('after-kill', 'data-open', [['open', ''], ['read', '', 'recovered'], ['seed', 'five', 'seeded'],
            ['command', 'second-context'], ['open', '?second-context', 'one'],
            ['writer'], ['command', 'delete', 'deleted'], ['command', 'finish', 'locked']])
        results += compare(3, 'killed after an acknowledged commit', kept({urls[0]:'sdmark_killed'}), got['recovered'],
                           ('idb', 'blob'))
        got = phase('after-delete', 'data-open', [['open', ''], ['read', '', 'left'], ['seed', 'six', 'seeded'],
            ['writer', 'all'], ['command', 'delete-all', 'locked']])
        deleted = [url for url in urls if urlsplit(url).hostname == 'alpha.test']
        results += compare(6, 'deleted site stays gone after a restart', {url:None for url in deleted}, got['left'])
        results += compare(6, 'other sites survive the deletion',
                           kept({url:value for url, value in same(urls, 'five').items() if url not in deleted}),
                           got['left'])
        got = phase('after-delete-all', 'data-open', [['open', ''], ['read', '', 'left'], ['seed', 'seven', 'seeded'],
            ['writer', 'all'], ['command', 'decay', 'locked']])
        results += compare(6, 'no site comes back after deleting all', none, got['left'])
        got = phase('after-decay', 'data-open', [['open', ''], ['read', '', 'left'], ['command', 'finish', 'locked']])
        results += compare(6, 'no site comes back after its decay', none, got['left'])
        words = [MARK, *(host for host in HOSTS if host not in ('localhost', '127.0.0.1')), 'epsilon.test', EMBEDDED]
        control = evidence/'site-data-scan-control'
        control.mkdir()
        (control/'wide').write_bytes(MARK.encode('utf-16-le'))
        boolean(5, 'control: the scan finds a wide marker', 'scan', len(plaintext_matches(control, words)) == 1)
        for root in (profile, other, *roots):
            matches = plaintext_matches(root, words)
            boolean(5, 'no plaintext', 'files', not matches, matches[:20])
    finally:
        for server in servers:
            server.shutdown()
            server.server_close()
        (evidence/'site-data-results.json').write_text(json.dumps(results, indent=1)+'\n')
        for line in summarize(results):
            print('{} site-data row {row} {case}: {kind} {passed}/{total}'.format(
                'PASS' if line['passed'] == line['total'] else 'FAIL', **line), flush=True)
    return [result for result in results if not result['ok']]
