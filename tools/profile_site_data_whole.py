# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""All stores of a site together, while they are being written, through every way a profile or a site ends.

profile_site_data.py checks each kind of data at rest. Here a page, a second tab, a
worker and a service worker of every site go on writing while the profile is locked,
quit or killed, or while sites are deleted or decay. Each writer counts up, waits for
its own last write and tells the server about it. So the server knows what a page was
promised, and the next process shows whether the promise was kept.
"""
import json
import os
from pathlib import Path
import re
import shutil
import ssl
import subprocess
import threading
import time
from urllib.parse import parse_qs, urlsplit

import profile_site_data as site_data
from profile_site_data import MARK, SiteHandler, compare, kept, plaintext_matches, run_phase, same, summarize

# What each context can write. A worker has neither document.cookie nor localStorage.
CONTEXTS = {'page': ('cookie', 'header', 'local', 'idb', 'bucket'), 'tab': ('cookie', 'header', 'local', 'idb', 'bucket'),
            'worker': ('header', 'idb'), 'serviceworker': ('header', 'idb')}
# A page that was told its commit is complete keeps it, whatever happens next. Cookies and
# localStorage are saved a moment later, so a kill may cost the last of them.
DURABLE = ('idb', 'bucket')
# The writers open buckets of their own, so profile_site_data.py would find more than its one.
AT_REST = tuple(kind for kind in site_data.KINDS if kind != 'bucket')
MANY = 300
# So many sites were written just before a lock.
CHANGED_SITES = (8, 24, 64)
DAMAGED_FILES = 30
# What a page can ask of a bucket that nothing else refers to.
CALLS = {'bucket.estimate':'bucket.estimate()', 'bucket.persisted':'bucket.persisted()', 'bucket.expires':'bucket.expires()',
         'bucket.setExpires':'bucket.setExpires(Date.now()+86400000)', 'bucket.getDirectory':'bucket.getDirectory()',
         'storageBuckets.open':'openBucket()', 'storageBuckets.keys':'navigator.storageBuckets.keys()',
         'indexedDB.open':"requested(bucket.indexedDB.open('sdmark_open',1))", 'indexedDB.databases':'bucket.indexedDB.databases()',
         'indexedDB.deleteDatabase':"requested(bucket.indexedDB.deleteDatabase('sdmark_none'))",
         'caches.open':"bucket.caches.open('sdmark')", 'caches.has':"bucket.caches.has('sdmark')", 'caches.keys':'bucket.caches.keys()',
         'caches.match':"bucket.caches.match('/cacheable')", 'caches.delete':"bucket.caches.delete('sdmark')"}
# What a page can keep of such a bucket, and a write through it.
KEPT_PARTS = {'database':dict(make="openIn(bucket.indexedDB,'sdmark_kept',true)", use="writeTo(left,'kept','sdmark_kept')"),
              'database of the page':dict(make="openIn(indexedDB,'sdmark_kept',true)", use="writeTo(left,'kept','sdmark_kept')"),
              'cache':dict(make="bucket.caches.open('sdmark')", use="left.put('/kept',new Response('sdmark_kept'))"),
              'directory':dict(make='bucket.getDirectory()', use="left.getFileHandle('sdmark_kept',{create:true})"),
              'file stream':dict(make="bucket.getDirectory().then(d=>d.getFileHandle('sdmark_kept',{create:true})).then(f=>f.createWritable())",
                                 use="left.write('sdmark_kept').then(()=>left.close())")}
# Steps of one page, and which objects of a connection exist after each. An open connection needs its
# factory; nothing may outlive the last use of it or its document.
OPEN = ("openBucket().then(async bucket=>{const db=await openIn(bucket.indexedDB,'sdmark_watched',true);window.left=db;"
        "watch({bucket,factory:bucket.indexedDB,database:db})})")
LIFETIMES = {'the page keeps the open connection':(OPEN, ['database', 'factory']),
             'the page has closed it':('left.close()', ['database']),
             'the page has let go of it':('left=null', []),
             'the page lets go of an open one':(OPEN+'.then(()=>{left=null})', []),
             'its document has ended':('endFrame({calls})', [])}
# A connection that is still open in the browser would block this.
DELETE_WATCHED = ("openBucket().then(bucket=>Promise.all(['sdmark_watched','sdmark_frame'].map(name=>"
                  "answered(requested(bucket.indexedDB.deleteDatabase(name))))))")
DROP_ROUNDS = 5
# Runs with pages that navigate without a pause, how often each page does, and after how many
# documents one site is damaged.
MOVING_RUNS, MOVES, MOVES_BEFORE_DAMAGE = 5, 150, 20
# What a profile that damage closed may give as the reason: an I/O or an integrity error, see cef_types.h.
# "Cancelled" is no reason.
DAMAGE_RESULTS = (4, 5)
# What a page of a damaged site gets when it is opened: ERR_NETWORK_ACCESS_DENIED.
REFUSED = -138
# How a profile with one damaged file may end. Anything else is an error.
FINE, SITE_LOST, PROFILE_REFUSED = 'all sites fine', 'one site lost', 'profile refused'
WAYS = ('changed', 'cut', 'removed')
# How many damaged files of the `each-file` group are put back afterwards.
RESTORED = 4
# The two passwords that profile_api_consumer.cc tries with --which, by its answer.
PASSWORDS = {1: 'CPP_PROFILE_PASSWORD_09fd1d7c\u00e4\U0001f331', 2: 'CPP_PROFILE_NEXT_6b20\u00f6'}
# See alloy_password_result_t.
CHANGED, LOCKED_FIRST = 0, 2
# After how many milliseconds of a change of the password the process dies. Below writing pages the change takes about
# 600, so these are before, around and after the moment when it is written.
CHANGE_KILLS = (0, 250, 500, 575, 650, 850)
# How the profile locks during a change, and after how many milliseconds: in the first derivation, in the second, and
# about when it is written. The moment is not exact, and the answer has to be right whenever it comes.
CHANGE_LOCKS = (('lock', 100), ('sleep', 100), ('block', 100), ('lock', 350), ('block', 500))
DOWNLOAD = bytes(range(256))*4096
START_DOWNLOAD = "(()=>{const a=document.createElement('a');a.href='/download';a.download='sdmark';document.body.append(a);a.click();return true})()"

WRITERS = r'''
// Runs in pages, workers and service workers. One key per writer in each store.
const WHERE=typeof document==='undefined'?(typeof clients==='undefined'?'worker':'serviceworker'):'page';
const writerKey=writer=>('sdmark_w_'+writer+'_'+location.protocol.slice(0,-1)).replaceAll('-','_');
const connections=new Map();
// The step each writer of this context is in, by its key. Shown when one stands still.
const steps=new Map();
const at=(key,step)=>steps.set(key,step);
function openIn(factory,key,create){return new Promise((resolve,reject)=>{const request=factory.open(key,1);
  request.onupgradeneeded=()=>{if(create)request.result.createObjectStore('sdmark_writes',{keyPath:'id'});else request.transaction.abort()};
  request.onsuccess=()=>resolve(request.result);request.onerror=()=>reject(request.error)})}
// The page keeps its connection, so a store is open when the profile ends. Others open it each time.
async function putIn(factory,key,value,keep){
  at(key,'open the database');
  const db=connections.get(key)??await openIn(factory,key,true);if(keep)connections.set(key,db);
  await writeTo(db,key,value);
  if(!keep)db.close()}
function writeTo(db,key,value){at(key,'transaction');
  return new Promise((resolve,reject)=>{const tx=db.transaction('sdmark_writes','readwrite');
    const put=tx.objectStore('sdmark_writes').put({id:1,text:value,blob:new Blob([value.repeat(100)])});
    put.onsuccess=()=>at(key,'commit');tx.oncomplete=resolve;tx.onerror=tx.onabort=()=>reject(tx.error??Error('aborted'))})}
async function getIn(factory,key){
  if(!(await factory.databases()).some(db=>db.name===key))return null;
  const db=await openIn(factory,key,false);
  const found=await new Promise((resolve,reject)=>{const request=db.transaction('sdmark_writes').objectStore('sdmark_writes').get(1);
    request.onsuccess=()=>resolve(request.result??null);request.onerror=()=>reject(request.error)});
  const whole=!found||await found.blob.text()===found.text.repeat(100);db.close();
  return whole?found?.text??null:'the blob belongs to another write'}
const cookieIn=(text,key)=>text.split('; ').find(c=>c.startsWith(key+'='))?.slice(key.length+1)??null;
const STORES={
  cookie:{write:(key,value)=>{document.cookie=key+'='+value+'; Path=/; Max-Age=86400; SameSite=Lax'},
    read:key=>cookieIn(document.cookie,key)},
  header:{write:async(key,value)=>{await(await fetch('/writer-cookie?'+new URLSearchParams({key,value}))).text()},
    read:async key=>cookieIn((await(await fetch('/echo',{cache:'no-store'})).json()).join('; '),key)},
  local:{write:(key,value)=>localStorage.setItem(key,value),read:key=>localStorage.getItem(key)},
  idb:{write:(key,value,keep)=>putIn(indexedDB,key,value,keep),read:key=>getIn(indexedDB,key)},
  bucket:{write:async(key,value,keep)=>{at(key,'open the bucket');
    return putIn((await navigator.storageBuckets.open(key)).indexedDB,key,value,keep)},
    read:async key=>(await navigator.storageBuckets.keys()).includes(key)?
      getIn((await navigator.storageBuckets.open(key)).indexedDB,key):null}};
const storeOf=writer=>STORES[writer.split('-')[1]];
async function writeOn(writer,tag){
  for(let n=1;;n++){let error='';at(writerKey(writer),'write');
    try{await storeOf(writer).write(writerKey(writer),'sdmark_'+tag+'_'+n,writer.startsWith('page'))}
    catch(e){error=e.name+' '+e.message}
    at(writerKey(writer),'tell the server');await tell({writer,tag,n,error});if(error)return}}
// A request that fails is told as well, and tried again: nobody else's deletion may cost this site one.
async function tell(news){for(const lost=[];;){
  try{await(await fetch('/ack',{method:'POST',body:JSON.stringify({...news,lost})})).text();return}
  catch(error){lost.push(error.message);if(lost.length>100)throw error;await new Promise(r=>setTimeout(r,20))}}}
const startOwn=(writers,tag)=>Promise.all(writers.map(writer=>writeOn(writer,tag).catch(()=>{})));
self.addEventListener('message',event=>{
  if(event.data?.steps)event.ports[0].postMessage(Object.fromEntries(steps));
  if(!event.data?.writers)return;
  const done=startOwn(event.data.writers,event.data.tag);event.waitUntil?.(done)});
// The steps of all writers that this page started. A context that does not answer says so.
const helpers=new Map();
async function writerSteps(writers){
  const askSteps=target=>new Promise(resolve=>{const channel=new MessageChannel();
    channel.port1.onmessage=event=>resolve(event.data);setTimeout(()=>resolve(null),5000);
    target.postMessage({steps:true},[channel.port2])});
  const known={};for(const [where,target] of helpers)known[where]=await askSteps(target);
  known.page=known.tab=Object.fromEntries(steps);
  return Object.fromEntries(writers.map(writer=>{const mine=known[writer.split('-')[0]];
    return[writer,mine?mine[writerKey(writer)]??'not started':'its context does not answer']}))}
// Every writer of this page, and those of its worker and service worker.
async function startWriters(writers,tag){
  const of=where=>writers.filter(writer=>writer.startsWith(where+'-'));
  if(of('worker').length){const worker=new Worker('/writers.js');helpers.set('worker',worker);
    worker.postMessage({writers:of('worker'),tag})}
  if(of('serviceworker').length){
    const registration=await navigator.serviceWorker.register('/writers.js',{scope:'/writers/'});
    const worker=registration.active??registration.waiting??registration.installing;
    if(worker.state!=='activated')await new Promise(resolve=>worker.addEventListener('statechange',
      ()=>worker.state==='activated'&&resolve()));
    helpers.set('serviceworker',worker);worker.postMessage({writers:of('serviceworker'),tag})}
  startOwn([...of('page'),...of('tab')],tag);return true}
async function writeOnce(writers,value){for(const writer of writers)await storeOf(writer).write(writerKey(writer),value);return true}
async function readWriters(writers){const found={};
  for(const writer of writers)found[writer]=await storeOf(writer).read(writerKey(writer));return found}
// Stores that no profile keeps: Cache Storage, a service worker, a managed file and the HTTP cache.
async function fillMemory(value){
  await(await caches.open('sdmark_cache')).put('/cached',new Response(value));
  await navigator.serviceWorker.register('/writers.js',{scope:'/memory/'});
  const file=await(await(await navigator.storage.getDirectory()).getFileHandle('sdmark_file',{create:true})).createWritable();
  await file.write(value);await file.close();return readMemory()}
async function readMemory(){
  const cached=await caches.match('/cached');let file=null;
  try{file=await(await(await(await navigator.storage.getDirectory()).getFileHandle('sdmark_file')).getFile()).text()}
  catch(error){if(error.name!=='NotFoundError')throw error}
  return{cache:cached?await cached.text():null,file,
    serviceworker:(await navigator.serviceWorker.getRegistrations()).some(r=>r.scope.endsWith('/memory/')),
    // The server gives every request another answer, so an old one comes from the cache.
    http:await(await fetch('/cacheable')).text()}}
// A damaged store may answer with an error or end the page, but never with "nothing there".
// Several writers make a table with the host.
async function reportDamaged(){
  const {writer,run}=Object.fromEntries(new URLSearchParams(location.search));
  const read=async one=>{try{return await storeOf(one).read(writerKey(one))}catch(error){return 'error '+error.name}};
  let found;if(!writer.includes(','))found=await read(writer);
  else{found={host:location.hostname,values:{}};for(const one of writer.split(','))found.values[one]=await read(one)}
  await(await fetch('/report',{method:'POST',body:JSON.stringify({run,found})})).text();
  document.title='ALLOY_ENCRYPTED:1:done'}
// A document that commits and leaves for the next one at once. Its write opens the stored files of its site.
async function moveOn(next){localStorage.sdmark_moving=next;
  await putIn(indexedDB,writerKey('page-idb'),'sdmark_moving_'+next);
  if(next)location.replace(next);else document.title='ALLOY_ENCRYPTED:1:done'}
// How a promise ended. The limit only ends a run that hangs.
const answered=promise=>Promise.race([promise.then(()=>'answer',error=>'error '+error?.name),
  new Promise(resolve=>setTimeout(()=>resolve('no answer'),20000))]);
const requested=request=>new Promise((resolve,reject)=>{request.onsuccess=()=>resolve(request.result);request.onerror=()=>reject(request.error)});
// Which of the watched objects still exist. Ask after a garbage collection.
const watched=new Map();
const watch=objects=>{for(const [name,object] of Object.entries(objects))watched.set(name,new WeakRef(object))};
const existing=()=>[...watched].filter(([,object])=>object.deref()).map(([name])=>name).sort();
const openBucket=()=>navigator.storageBuckets.open('sdmark_dropped');
// A document that ends while it has a connection, a transaction and all these calls under way.
async function endFrame(calls){const frame=document.createElement('iframe');frame.src='/';
  await new Promise(resolve=>{frame.onload=resolve;document.body.append(frame)});
  const inside=code=>frame.contentWindow.eval(code);
  await inside("openBucket().then(async bucket=>{window.bucket=bucket;window.db=await openIn(bucket.indexedDB,'sdmark_frame',true)})");
  watch({document:frame.contentDocument,bucket:inside('bucket'),factory:inside('bucket.indexedDB'),database:inside('db')});
  inside("void writeTo(db,'frame','sdmark_frame').catch(()=>{})");
  for(const call of calls)inside(`void Promise.resolve(${call}).catch(()=>{})`);
  frame.remove();return true}
// Runs an expression in a frame of another site inside this page.
function inFrame(url,expression){return new Promise((resolve,reject)=>{const frame=document.createElement('iframe');
  frame.src=url+'frame-tools';
  addEventListener('message',function answer(event){if(event.source!==frame.contentWindow)return;
    if(event.data==='ready'){frame.contentWindow.postMessage({expression},'*');return}
    removeEventListener('message',answer);frame.remove();event.data.error?reject(Error(event.data.error)):resolve(event.data.found)});
  document.body.append(frame)})}
'''

FRAME = b'''<!doctype html><script src="/helpers.js"></script><script src="/writers.js"></script><script>
addEventListener('message',async event=>{if(!event.data?.expression)return;
  try{parent.postMessage({found:await(0,eval)(event.data.expression)},'*')}catch(error){parent.postMessage({error:String(error)},'*')}});
parent.postMessage('ready','*')</script>'''

# Driver steps, see EXTRA_STEPS in profile_site_data.py.
STEPS = r'''
  each:(where,label,{expression,only})=>each(where??suffix,expression,only),
  tabs:async()=>{await command('second-tabs');await open('?second-tab')},
  start:async(tag,label,{where,writers})=>{await Promise.all(Object.entries(writers).map(([url,mine])=>
    value(page(url,where??suffix),`startWriters(${JSON.stringify(mine)},${JSON.stringify(tag)})`)))},
  // Which step each of these writers is in, by its key in /acks.
  stuckAt:waiting=>Promise.all(waiting.map(async key=>{const [host,writer]=key.split('|');
    const url=urls.find(url=>new URL(url).host===host),c=page(url,writer.startsWith('tab-')?'?second-tab':suffix)??page(url);
    return key+' at: '+await value(c,`writerSteps(${JSON.stringify([writer])})`).then(steps=>steps[writer],String)})),
  // Every named writer finishes `more` further writes. The limit only ends a run that hangs.
  progress:async(more,label,{server,writers})=>{
    const acks=async()=>(await fetch(server+'acks')).json(),before=await acks();
    for(let n=0;n<3000;n++){const now=await acks(),failed=writers.filter(key=>now[key]?.error);
      if(failed.length)throw Error('a writer failed: '+failed.map(key=>key+' '+now[key].error).join('; '));
      const waiting=writers.filter(key=>(now[key]?.n??0)<(before[key]?.n??0)+more);if(!waiting.length)return;
      if(n===2999)throw Error('writers stand still: '+(await EXTRA_STEPS.stuckAt(waiting)).join('; '));await sleep(100)}},
  records:async()=>{const before=(await events()).filter(e=>e.event==='records').length;await command('list-records');
    return until(async()=>{const found=(await events()).filter(e=>e.event==='records');
      return found.length>before?found.at(-1).records.map(r=>r.domain).sort():null},'record list')},
  // A bucket that a page has let go of. Each of `calls` still waits when the garbage collection comes;
  // each of `uses` begins after it, with the one thing that `make` left.
  dropped:async(url,label,{calls,uses,rounds})=>{const c=page(url),found={};
    const note=(name,answer)=>(found[name]??=[]).push(answer),collect=()=>c.send('HeapProfiler.collectGarbage');
    for(let n=0;n<rounds;n++){
      for(const [name,call] of Object.entries(calls)){await value(c,'openBucket().then(bucket=>{window.bucket=bucket;return true})');
        const answer=value(c,`(()=>{const answer=answered(${call});bucket=null;return answer})()`);await collect();note(name,await answer)}
      for(const [name,{make,use}] of Object.entries(uses)){await value(c,`openBucket().then(async bucket=>{window.left=await ${make};return true})`);
        await collect();note(name,await value(c,`answered(${use})`));await value(c,'left=null;true')}}
    return found},
  // What exists after each of these steps of a page, each followed by a garbage collection.
  existing:async(url,label,{steps})=>{const c=page(url),found={};
    for(const [name,step] of Object.entries(steps)){await value(c,`Promise.resolve(${step}).then(()=>true)`);
      for(let n=0;n<3;n++){await c.send('HeapProfiler.collectGarbage');await sleep(100)}
      found[name]=await value(c,'existing()')}
    return found},
  sleep:milliseconds=>sleep(milliseconds),
  event:name=>waitEvent(name),
  request:async url=>{const answer=await fetch(url);if(!answer.ok)throw Error(url+' '+answer.status)},
  now:async()=>Date.now(),
  fill:async(directory,label,{leave})=>{const {statfs,writeFile}=await import('node:fs/promises');const s=await statfs(directory);
    await writeFile(directory+'/filler',Buffer.alloc(s.bavail*s.bsize-leave))},
  empty:async directory=>{const {rm}=await import('node:fs/promises');await rm(directory+'/filler')},
  visit:async(expression,label,{sites})=>{const queue=[...sites];
    await Promise.all(urls.map(async url=>{const c=page(url);
      for(let site;site=queue.shift();){await c.send('Page.navigate',{url:site});
        await until(async()=>await value(c,`location.href===${JSON.stringify(site)}&&document.readyState==='complete'&&typeof writeOnce==='function'`),'document '+site);
        await value(c,expression)}}))},
'''


class WriterHandler(SiteHandler):
    """The sites of profile_site_data.py, and a memory of what each writer was promised."""
    lock = threading.Lock()
    acks, reports, lost = {}, {}, []
    answers = 0
    # By run: what hears of every document that its navigating pages ask for.
    on_move = {}
    # The second half of a download waits for this.
    rest_of_download = threading.Event()

    def reply(self, kind, body, cookie=None, cache='no-store'):
        self.send_response(200)
        if cookie:
            self.send_header('Set-Cookie', cookie)
        self.send_header('Content-Type', kind)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', cache)
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        try:
            self.answer()
        except (ConnectionError, ssl.SSLError):
            pass  # Pages end in the middle of their requests here.

    def do_POST(self):
        try:
            self.listen()
        except (ConnectionError, ssl.SSLError):
            pass

    def answer(self):
        url = urlsplit(self.path)
        if url.path == '/':
            self.reply('text/html', b'<!doctype html><body><script src="/writers.js"></script><script src="/helpers.js"></script></body>')
        elif url.path == '/damaged':
            self.reply('text/html', b'<!doctype html><script src="/writers.js"></script><script>reportDamaged()</script>')
        elif url.path == '/moving':
            self.reply('text/html', moving_document(parse_qs(url.query), self.on_move).encode())
        elif url.path == '/frame-tools':
            self.reply('text/html', FRAME)
        elif url.path == '/writers.js':
            self.reply('text/javascript', WRITERS.encode())
        elif url.path == '/download':
            self.download()
        elif url.path == '/rest-of-download':
            self.rest_of_download.set()
            self.reply('text/plain', b'ok')
        elif url.path == '/acks':
            with self.lock:
                body = json.dumps(self.acks).encode()
            self.reply('application/json', body)
        elif url.path == '/cacheable':
            with self.lock:
                WriterHandler.answers += 1
                body = f'{MARK}_answer_{self.answers}'
            self.reply('text/plain', body.encode(), cache='max-age=86400')
        elif url.path == '/writer-cookie':
            query = parse_qs(url.query)
            self.reply('text/plain', b'set', '{}={}; Path=/; Max-Age=86400; HttpOnly; SameSite=Lax'.format(
                query['key'][0], query['value'][0]))
        else:
            super().do_GET()

    def download(self):
        self.send_response(200)
        self.send_header('Content-Type', 'application/octet-stream')
        self.send_header('Content-Disposition', 'attachment; filename="download.bin"')
        self.send_header('Content-Length', str(len(DOWNLOAD)))
        self.end_headers()
        self.wfile.write(DOWNLOAD[:len(DOWNLOAD)//2])
        self.wfile.flush()
        self.rest_of_download.wait(600)
        self.wfile.write(DOWNLOAD[len(DOWNLOAD)//2:])

    def listen(self):
        told = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        with self.lock:
            if self.path == '/ack':
                key = ack_key(self.headers['Host'], told['writer'], told['tag'])
                self.acks[key] = dict(n=told['n']-bool(told['error']), error=told['error'])
                if told['lost']:
                    self.lost.append((key, *told['lost'][:3]))
            else:
                self.reports.setdefault(told['run'], []).append(told['found'])
        self.reply('text/plain', b'ok')


def moving_document(query, hooks):
    """A document that commits and leaves for the next one at once. It names its run, so that a late request
    never reaches the hook of another one."""
    run, number = query['run'][0], int(query.get('n', ['0'])[0])
    if hook := hooks.get(run):
        hook(number)
    following = f"'/moving?run={run}&n={number+1}'" if number < MOVES else "''"
    return f'<!doctype html><script src="/writers.js"></script><script>moveOn({following})</script>'


def ack_key(host, writer, tag):
    return f'{host}|{writer}|{tag}'


def writers(url, contexts=tuple(CONTEXTS)):
    """The writers a page can start. Buckets and service workers need a secure context."""
    parts = urlsplit(url)
    secure = parts.scheme == 'https' or parts.hostname in ('localhost', '127.0.0.1')
    return [f'{context}-{kind}' for context in contexts for kind in CONTEXTS[context]
            if secure or context != 'serviceworker' and kind != 'bucket']


def promised(found, acked, tag):
    """The value is a write of this tag, and not older than the last one the page was told about.

    The next write may have ended before its message, but never a second one."""
    match = re.fullmatch(f'{MARK}_{tag}_([0-9]+)', found or '')
    return bool(match) and acked <= int(match[1]) <= acked+1


def possible(found, acked, tag, before):
    """What may be left of a store that is saved a moment later: nothing newer than was written,
    and nothing that is neither a write of this tag nor the value from before."""
    match = re.fullmatch(f'{MARK}_{tag}_([0-9]+)', found or '')
    return found == before or bool(match) and int(match[1]) <= acked+1


def judge(row, case, urls, found, acks, tag, before=None, killed=False):
    """One result per writer after the profile ended while `tag` was written. `before` holds the
    values the process started with; it matters only after a kill."""
    results = []
    for url in urls:
        for writer in writers(url):
            acked = acks.get(ack_key(urlsplit(url).netloc, writer, tag), dict(n=0))['n']
            value, kind = found[url][writer], writer.split('-')[1]
            old = (before or {}).get(url, {}).get(writer)
            ok = (possible(value, acked, tag, old) if killed and kind not in DURABLE else promised(value, acked, tag))
            results.append(dict(row=row, case=case, url=url, kind=writer, ok=ok, expected=f'{tag} {acked}', found=value))
    return results


def gone(row, case, urls, found):
    return [dict(row=row, case=case, url=url, kind=writer, ok=found[url][writer] is None, expected=None,
                 found=found[url][writer]) for url in urls for writer in writers(url)]


def site_of(url):
    host = urlsplit(url).hostname
    return 'epsilon.test' if host == 'shop.epsilon.test' else host


def whole_or_gone(row, case, urls, found, acks, tag, before):
    """A kill during a deletion leaves each site either untouched or without anything."""
    results = []
    for site in sorted({site_of(url) for url in urls}):
        mine = [url for url in urls if site_of(url) == site]
        kept_ = judge(row, case, mine, found, acks, tag, before, killed=True)
        lost = gone(row, case, mine, found)
        # Every durable writer was promised something, so one of them present means the site is there.
        results += lost if all(result['ok'] for result in lost if result['kind'].split('-')[1] in DURABLE) else kept_
    return results


def damage(path, way):
    """Change one stored file: one bit, half of it missing, or all of it."""
    if way == 'removed':
        path.unlink()
        return
    body = bytearray(path.read_bytes())
    if way == 'cut':
        body = body[:len(body)//2]
    else:
        body[len(body)//2] ^= 1
    path.write_bytes(body)


def damage_all(profile):
    """Change every stored file, so that the next read of any of them meets the damage. The process goes on
    writing meanwhile, and some files are gone before their turn."""
    for path in sorted(profile.rglob('*')):
        try:
            if path.is_file():
                damage(path, 'changed')
        except (FileNotFoundError, IndexError):
            pass


def damage_after(needed, folder):
    """A hook for `on_move` that damages the files in this folder once, when a page asks for document `needed`. Requests
    have threads of their own, and one can still be running when the next run has begun."""
    lock, done = threading.Lock(), []

    def on_move(number):
        with lock:
            first = number >= needed and not done
            if first:
                done.append(number)
        # Without the lock, so that the other page goes on navigating meanwhile.
        if first:
            damage_all(folder)
    return on_move


def refused_hosts(errors):
    """The sites whose pages could not be opened because of their damage."""
    return {urlsplit(error['url']).hostname for error in errors if error['code'] == REFUSED}


def each_file_end(found, hosts, value, events):
    """What one damaged file led to, from the tables of the pages. A damaged store may answer with an error, or
    the page ends without a report and its site cannot be opened again. Nothing is ever empty."""
    if 'refused' in events:
        return PROFILE_REFUSED
    # Before anything that would explain it: a page that has seen an empty store is wrong, whatever came after.
    if any(answer != value and not str(answer).startswith('error') for page in found for answer in page['values'].values()):
        return 'empty store'
    if 'closed' in events:
        return PROFILE_REFUSED if events['closed'][0]['result'] in DAMAGE_RESULTS else 'closed without a reason'
    if 'renderer-gone' in events:
        return 'a renderer was ended'
    if [event['result'] for event in events.get('locked', ())] != [0]:
        return 'lock with an error'
    whole = {page['host'] for page in found if set(page['values'].values()) == {value}}
    reported, refused = {page['host'] for page in found}, refused_hosts(events.get('load-error', ()))
    if set(hosts)-reported-refused:
        return 'a page ended without a reason'
    lost = set(hosts)-whole | refused
    if {row['domain'] for row in events['records'][-1]['records'] if row['damaged']} != {site_of(f'https://{host}/') for host in lost}:
        return 'the list names other damaged sites'
    return FINE if not lost else SITE_LOST if len(lost) == 1 else 'several sites lost'


def outcome(found, value, unlocked):
    """What damage led to, from the answers of the pages and whether the password still worked."""
    if any(answer != value and not str(answer).startswith('error') for answer in found):
        return 'empty'
    if not unlocked:
        return 'locked out'
    return 'unharmed' if found and set(found) == {value} else 'error'


def change_agrees(result, before, after):
    """Whether the one password that opens now (see PASSWORDS) is the one that the answer to a change names."""
    return after == {CHANGED: 3-before, LOCKED_FIRST: before}.get(result)


def spread(items, count):
    """At most `count` items, evenly from the whole list."""
    return items if len(items) <= count else [items[i*len(items)//count] for i in range(count)]


class Whole:
    """The profiles, sites and results of one run."""

    def __init__(self, out, evidence, profile_hashes):
        self.out, self.root, self.hashes = out, evidence/'site-data-whole', profile_hashes
        self.root.mkdir()
        WriterHandler.acks.clear()
        WriterHandler.reports.clear()
        WriterHandler.lost.clear()
        self.servers, urls, self.key = site_data.fixture(self.root, WriterHandler)
        by = {(urlsplit(url).scheme, urlsplit(url).hostname):url for url in urls}
        # The first one is deleted. It and its https page share one record.
        self.urls = [by[key] for key in (('http', 'alpha.test'), ('https', 'beta.test'), ('https', 'alpha.test'),
                                         ('https', 'gamma.co.uk'), ('https', 'shop.epsilon.test'), ('http', 'localhost'))]
        self.first = [url for url in self.urls if site_of(url) == 'alpha.test']
        self.others = [url for url in self.urls if url not in self.first]
        self.server = f'http://127.0.0.1:{self.servers[0].server_port}/'
        self.results, self.roots, self.profiles, self.reports = [], [], [], []

    def profile(self, name):
        self.profiles.append(self.root/name)
        return self.profiles[-1]

    def phase(self, name, mode, profile, steps, urls=None, **options):
        # In a measured phase a lock that gave up on a store is a result, not the end of the run.
        found, used = run_phase(self.out, self.root, name, 'data-measured' if mode == 'data-open' else mode, profile,
                                urls or self.urls, self.key, steps, extra_steps=STEPS, **options)
        self.roots += used
        for ending in ('relock', 'locked'):
            if mode == 'data-open' and (locked := self.event(name, ending)):
                self.results.append(dict(row=2, case='every store closes before the lock gives up', url=name, kind=ending,
                                         ok=locked['result'] == 0, expected=0, found=locked['result']))
                self.reports.append(f"{name}: {ending} {locked['milliseconds']} ms, result {locked['result']}")
        print('PHASE site-data-whole-'+name, flush=True)
        return found

    def acks(self):
        with WriterHandler.lock:
            return dict(WriterHandler.acks)

    def boolean(self, row, case, kind, ok, found=None):
        self.results.append(dict(row=row, case=case, url='', kind=kind, ok=bool(ok), expected=True, found=found))

    def events(self, name):
        """The native events of a finished phase, by kind."""
        lines, events = (self.root/('data-'+name)/'stdio.log').read_text().splitlines(), {}
        for line in lines:
            if line.startswith('ENCRYPTED_EVENT '):
                event = json.loads(line[16:])
                events.setdefault(event['event'], []).append(event)
        return events

    def event(self, name, event):
        """The first native event of this kind."""
        return self.events(name).get(event, [None])[0]

    def keys(self, tag, urls=None, contexts=tuple(CONTEXTS)):
        return [ack_key(urlsplit(url).netloc, writer, tag) for url in urls or self.urls for writer in writers(url, contexts)]

    def wait(self, tag, urls=None, contexts=tuple(CONTEXTS), more=3):
        return ['progress', more, None, dict(server=self.server, writers=self.keys(tag, urls, contexts))]

    def write(self, tag, urls=None):
        """Start every writer of these sites and let each one finish a few writes."""
        urls = urls or self.urls
        return [['tabs'], ['start', tag, None, dict(writers={
                    url:writers(url, ('page', 'worker', 'serviceworker')) for url in urls})],
                ['start', tag, None, dict(where='?second-tab', writers={url:writers(url, ('tab',)) for url in urls})],
                self.wait(tag, urls)]

    @staticmethod
    def values(row, case, found, expected):
        """Every value of every page is `expected`, or its entry when that is a dict."""
        wanted = lambda kind: expected[kind] if isinstance(expected, dict) else expected
        return [dict(row=row, case=case, url=url, kind=kind, ok=value == wanted(kind), expected=wanted(kind), found=value)
                for url, mine in found.items() for kind, value in mine.items()]

    def look(self, label, where=None, urls=None):
        """Everything the writers left, per page."""
        return ['look', where, label, urls or self.urls]

    def steps(self, *steps):
        """Flattens step lists. A look becomes one evaluation per page, because pages have different writers."""
        flat = []
        for step in steps:
            for one in step if step and isinstance(step[0], list) else [step]:
                if one[0] == 'look':
                    one = ['each', one[1], one[2], dict(only=one[3], expression='readWriters({}.filter('
                        "writer=>isSecureContext||!/bucket|serviceworker/.test(writer)))".format(
                            json.dumps(writers('https://any.test/'))))]
                flat.append(one)
        return flat

    # The groups. Each has its own profile.

    def writing(self):
        """Quit, lock, kill, lock and unlock, deletion of one and of all sites, all under writers."""
        profile, other = self.profile('writing'), self.profile('writing-other')
        static, none = lambda tag, urls: kept(same(urls, tag)), lambda urls: {url:None for url in urls}
        one = self.urls[0]
        self.phase('quit', 'data-create', profile, self.steps(['open', ''], ['open', '?other-profile', 'one'],
            ['seed', 'whole', 'seeded'], self.write('quit'),
            ['start', 'other', None, dict(where='?other-profile', writers={one:writers(one, ('page',))})],
            self.wait('other', [one], ('page',)), ['command', 'quit', 'quit']), other=other)
        got = self.phase('lock', 'data-open', profile, self.steps(['open', ''], ['open', '?other-profile', 'one'],
            ['read', '', 'static'], self.look('left'), self.look('other', '?other-profile', [one]), self.write('lock'),
            ['command', 'finish', 'locked']), other=other)
        acks = self.acks()
        self.results += compare(1, 'data at rest beside writers', static('whole', self.urls), got['static'], AT_REST)
        self.results += judge(1, 'quit while everything writes', self.urls, got['left'], acks, 'quit')
        theirs = {writer:value for writer, value in got['other'][one].items() if writer.startswith('page')}
        self.results += [dict(row=7, case='second profile keeps its own writes', url=one, kind=writer,
            ok=promised(value, acks[ack_key(urlsplit(one).netloc, writer, 'other')]['n'], 'other'), expected='other', found=value)
            for writer, value in theirs.items()]
        got = self.phase('kill', 'data-open', profile, self.steps(['open', ''], self.look('left'), self.write('kill')), kill=True)
        self.results += judge(1, 'lock while everything writes', self.urls, got['left'], self.acks(), 'lock')
        before = got['left']
        got = self.phase('relock', 'data-open', profile, self.steps(['open', ''], self.look('left'), self.write('relock'),
            ['relock'], self.look('relocked'), self.write('delete'), ['now', '', 'asked'], ['command', 'delete', 'deleted'], ['now', '', 'deleted'],
            self.wait('delete', self.others), ['records', '', 'records'], ['command', 'finish', 'locked']))
        self.reports.append(f"relock: one site deleted after {got['deleted']-got['asked']} ms, all others writing")
        self.results += judge(3, 'kill while everything writes', self.urls, got['left'], self.acks(), 'kill', before, killed=True)
        self.results += judge(2, 'lock and unlock while everything writes', self.urls, got['relocked'], self.acks(), 'relock')
        self.boolean(6, 'the deleted site is not listed', 'records', got['records'] ==
                     sorted({site_of(url) for url in self.others}), got['records'])
        before, tag = None, 'delete'
        for pause in (0, 40, 200):
            # The kill comes at another point of the deletion each time.
            name = f'delete-kill-{pause}'
            got = self.phase(name, 'data-open', profile, self.steps(['open', ''], ['read', '', 'static'], self.look('left'),
                self.write(name), ['command', 'delete'], ['sleep', pause]), kill=True)
            if before is None:
                self.results += compare(6, 'other sites keep their data', static('whole', self.others), got['static'], AT_REST)
                self.results += compare(6, 'deleted while it writes', none(self.first), got['static'])
                self.results += gone(6, 'deleted while it writes', self.first, got['left'])
                self.results += judge(6, 'other sites write on during a deletion', self.others, got['left'], self.acks(), tag)
            else:
                self.results += whole_or_gone(6, 'kill during the deletion of one site', self.first, got['left'], self.acks(), tag, before)
                self.results += judge(6, 'other sites after a kill during a deletion', self.others, got['left'], self.acks(),
                                      tag, before, killed=True)
            before, tag = got['left'], name
        got = self.phase('delete-all', 'data-open', profile, self.steps(['open', ''], self.look('left'), ['seed', 'all', 'seeded'],
            self.write('all'), ['command', 'delete-all', 'locked']))
        self.results += whole_or_gone(6, 'kill during the deletion of one site', self.first, got['left'], self.acks(), tag, before)
        self.results += judge(6, 'other sites after a kill during a deletion', self.others, got['left'], self.acks(),
                              tag, before, killed=True)
        got = self.phase('lock-kill', 'data-open', profile, self.steps(['open', ''], ['read', '', 'static'], self.look('left'),
            self.write('lockkill'), ['command', 'finish'], ['sleep', 20]), kill=True)
        self.results += compare(6, 'all sites deleted while they write', none(self.urls), got['static'])
        self.results += gone(6, 'all sites deleted while they write', self.urls, got['left'])
        before = got['left']
        got = self.phase('delete-all-kill', 'data-open', profile, self.steps(['open', ''], self.look('left'),
            self.write('allkill'), ['command', 'delete-all'], ['sleep', 60]), kill=True)
        self.results += judge(3, 'kill during a lock', self.urls, got['left'], self.acks(), 'lockkill', before, killed=True)
        before = got['left']
        got = self.phase('after-delete-all-kill', 'data-open', profile, self.steps(['open', ''], self.look('left'),
            ['command', 'finish', 'locked']))
        self.results += whole_or_gone(6, 'kill during the deletion of all sites', self.urls, got['left'], self.acks(), 'allkill', before)
        # A lock does not wait for a deletion that has just begun.
        self.phase('delete-lock', 'data-open', profile, self.steps(['open', ''], self.write('deletelock'),
            ['command', 'delete-and-lock', 'locked']))
        end = self.event('delete-lock', 'deletion-result')
        self.boolean(6, 'a deletion that a lock overtakes is answered', 'native', end and end['result'] in (0, 1), end)
        got = self.phase('after-delete-lock', 'data-open', profile, self.steps(['open', ''], self.look('left'), ['command', 'finish', 'locked']))
        self.results += gone(6, 'a site deleted right before a lock', self.first, got['left'])
        self.results += judge(6, 'other sites when a lock follows a deletion at once', self.others, got['left'], self.acks(), 'deletelock')
        # An app drops its context on any thread, also right when a lock or a deletion begins.
        self.phase('drop-lock', 'data-open', profile, self.steps(['open', ''], self.write('droplock'), ['command', 'drop-and-lock', 'locked']))
        self.phase('drop-delete', 'data-open', profile, self.steps(['open', ''], self.look('left'), self.write('dropdelete'),
            ['command', 'drop-and-delete', 'locked']))
        end = self.event('drop-delete', 'deletion-result')
        self.boolean(6, 'dropping the context does not cancel a deletion', 'native', end and end['result'] == 0, end)
        got = self.phase('after-drop', 'data-open', profile, self.steps(['open', ''], self.look('left'), ['command', 'finish', 'locked']))
        self.results += gone(6, 'a site deleted while the app drops its context', self.first, got['left'])
        self.results += judge(6, 'other sites when the app drops its context', self.others, got['left'], self.acks(), 'dropdelete')

    def decay(self):
        """Sites decay below their open pages, and while no browser runs."""
        none = {url:None for url in self.urls}
        for name, end, options in (('live', [['command', 'decay', 'locked']], {}),
                                   ('asleep', [['command', 'decay-policy', 'decay-policy']], dict(kill=True))):
            profile = self.profile('decay-'+name)
            self.phase('decay-'+name, 'data-create', profile, self.steps(['open', ''], ['seed', 'decay', 'seeded'],
                self.write('decay'+name), end), **options)
            time.sleep(3)  # The policy counts real time: two seconds after the last visit.
            got = self.phase('after-decay-'+name, 'data-open', profile, self.steps(['open', ''], ['read', '', 'static'],
                self.look('left'), ['command', 'finish', 'locked']))
            self.results += compare(6, 'decayed '+name, none, got['static'])
            self.results += gone(6, 'decayed '+name, self.urls, got['left'])

    def session(self):
        """A site whose data the user keeps for the session only, also when it had saved some before."""
        profile, second = self.profile('session'), [self.urls[1]]
        rest = [url for url in self.urls if url not in second]
        self.phase('session', 'data-create', profile, self.steps(['open', ''], ['seed', 'session', 'seeded'], self.write('before'),
            ['command', 'quit', 'quit']))
        got = self.phase('session-set', 'data-open', profile, self.steps(['open', ''], self.look('left'), self.write('set'),
            ['command', 'session-only', 'session-only'], self.wait('set'), ['command', 'quit', 'quit']))
        self.results += judge(1, 'control: saved before the setting', second, got['left'], self.acks(), 'before')
        # Such a site gets temporary cookies and localStorage, and its new pages may not use IndexedDB.
        light = [writer for writer in writers(second[0], ('page',)) if writer.split('-')[1] in ('cookie', 'header', 'local')]
        seen = lambda label: ['each', None, label, dict(only=second, expression=f'readWriters({json.dumps(light)})')]
        got = self.phase('session-kill', 'data-open', profile, self.steps(['open', ''], self.look('left', urls=rest),
            seen('old'), ['each', None, 'set', dict(only=second, expression=f"writeOnce({json.dumps(light)},'{MARK}_visit')")],
            seen('live'), self.write('kill-session', urls=rest)), kill=True)
        self.results += self.values(1, 'session-only site after a quit', got['old'], None)
        self.results += self.values(0, 'control: a session-only site works', got['live'], MARK+'_visit')
        self.results += judge(1, 'other sites beside a session-only one', rest, got['left'], self.acks(), 'set')
        before = got['left']
        got = self.phase('session-off', 'data-open', profile, self.steps(['open', ''], self.look('left', urls=rest), seen('old'),
            ['command', 'session-only-off', 'session-only-off'], ['command', 'quit', 'quit']))
        self.results += self.values(3, 'session-only site after a kill', got['old'], None)
        self.results += judge(3, 'other sites after a kill beside a session-only one', rest, got['left'], self.acks(),
                              'kill-session', before, killed=True)
        # An ordinary site again: now every store can be asked whether something had stayed.
        got = self.phase('session-after', 'data-open', profile, self.steps(['open', ''], ['read', '', 'static'], self.look('left'),
            ['command', 'finish', 'locked']))
        self.results += compare(1, 'nothing comes back once the setting is off', {second[0]:None}, got['static'])
        self.results += gone(1, 'nothing comes back once the setting is off', second, got['left'])

    def embedded(self):
        """A site with data of its own is also embedded in another one, first unlisted, then listed."""
        profile, kinds = self.profile('embedded'), ('local', 'idb', 'blob')
        outer, inner = self.urls[2], self.urls[1]
        frame = lambda expression: dict(only=[outer], expression=f'inFrame({json.dumps(inner)},{json.dumps(expression)})')
        got = self.phase('embedded', 'data-create', profile, self.steps(['open', ''], ['seed', 'own', 'seeded'],
            ['each', '', 'frame', frame('read()')], ['each', '', 'seeded-frame', frame("seed('framed').then(read)")],
            ['read', '', 'live'], ['command', 'quit', 'quit']))
        self.results += compare(8, 'an embedded site does not see its record', {outer:None}, got['frame'], kinds)
        self.results += compare(0, 'control: an embedded site has data', {outer:same([inner], 'framed')[inner]}, got['seeded-frame'], kinds)
        self.results += compare(8, 'a frame leaves the record alone', same(self.urls, 'own'), got['live'])
        # urls[0] and urls[2] are one site, so its list covers both.
        got = self.phase('embedded-listed', 'data-open', profile, self.steps(['open', ''], ['read', '', 'static'],
            ['each', '', 'frame', frame('read()')], ['command', 'list-embed', 'embed-listed'],
            ['each', '', 'listed', frame('read()')], ['each', '', 'seeded-frame', frame("seed('listed').then(read)")],
            ['command', 'quit', 'quit']))
        self.results += compare(8, 'a frame is not saved into the record', kept(same(self.urls, 'own')), got['static'])
        self.results += compare(8, 'an embedded site is not saved', {outer:None}, got['frame'], kinds)
        self.results += compare(8, 'a listed embedded site uses its record', {outer:same([inner], 'own')[inner]}, got['listed'], kinds)
        got = self.phase('embedded-after', 'data-open', profile, self.steps(['open', ''], ['read', '', 'static'],
            ['command', 'finish', 'locked']))
        self.results += compare(8, 'what a listed frame wrote is saved', {inner:same([inner], 'listed')[inner]}, got['static'], kinds)
        rest = [url for url in self.urls if url != inner]
        self.results += compare(8, 'other sites after a listed frame', kept(same(rest, 'own')), got['static'])

    def memory(self):
        """What the docs say stays in memory is gone after a lock and after a quit."""
        profile, one, value = self.profile('memory'), dict(only=[self.urls[1]]), MARK+'_memory'
        read, fill = dict(one, expression='readMemory()'), dict(one, expression=f"fillMemory('{value}')")
        got = self.phase('memory', 'data-create', profile, self.steps(['open', ''], ['each', '', 'filled', fill], ['each', '', 'live', read],
            ['relock'], ['each', '?relocked', 'relocked', read], ['each', '?relocked', 'again', fill], ['command', 'quit', 'quit']))
        got |= self.phase('memory-after', 'data-open', profile, self.steps(['open', ''], ['each', '', 'restarted', read],
            ['command', 'finish', 'locked']))
        seen = {name:got[name][self.urls[1]] for name in ('filled', 'live', 'relocked', 'again', 'restarted')}
        wanted = dict(cache=value, file=value, serviceworker=True, http=seen['filled']['http'])
        self.results += self.values(0, 'control: memory stores work', {self.urls[1]:seen['live']}, wanted)
        for name, old in (('relocked', 'live'), ('restarted', 'again')):
            for kind, empty in (('cache', None), ('file', None), ('serviceworker', False)):
                self.boolean(1, f'memory store is empty: {name}', kind, seen[name][kind] == empty, seen[name][kind])
            self.boolean(1, f'memory store is empty: {name}', 'http', seen[name]['http'] != seen[old]['http'], seen[name]['http'])

    def last_moment(self):
        """A page whose first use of localStorage is the last thing it does."""
        profile = self.profile('last-moment')
        for number, end in enumerate((('quit', 'quit'), ('finish', 'locked'))):
            self.phase(f'leaving-{number}', 'data-open' if number else 'data-create', profile, self.steps(['open', ''],
                ['set-and-end', *end]))
            got = self.phase(f'left-{number}', 'data-open', profile, self.steps(['open', ''], ['read', '', 'last'],
                ['seed', 'between', 'seeded'], ['command', 'finish', 'locked']))
            self.results += compare(1, 'first localStorage use at '+('lock' if number else 'quit'),
                                    site_data.last(same(self.urls, 'any')), got['last'], ('local',))

    def dropped(self):
        """A page that lets go of a bucket gets every answer it waits for, and what it keeps goes on working."""
        page, calls = self.urls[-1], json.dumps(list(CALLS.values()))
        steps = {name:step.replace('{calls}', calls) for name, (step, _) in LIFETIMES.items()}
        got = self.phase('dropped', 'data-create', self.profile('dropped'), self.steps(['open', ''],
            ['dropped', page, 'answers', dict(calls=CALLS, uses=KEPT_PARTS, rounds=DROP_ROUNDS)],
            ['existing', page, 'existing', dict(steps=steps)],
            ['each', '', 'deleted', dict(only=[page], expression=DELETE_WATCHED)], ['command', 'finish', 'locked']))
        for name, answers in got['answers'].items():
            case = 'its call is answered' if name in CALLS else 'what the page kept of it works'
            self.results += [dict(row=11, case='a dropped bucket: '+case, url=page, kind=name, ok=answer == 'answer',
                                  expected='answer', found=answer) for answer in answers]
        for name, (_, left) in LIFETIMES.items():
            self.boolean(11, 'what exists: '+name, 'objects', got['existing'][name] == left, got['existing'][name])
        self.boolean(11, 'no connection is left in the browser', 'idb', got['deleted'][page] == ['answer', 'answer'], got['deleted'][page])
        gone = self.event('dropped', 'renderer-gone')
        self.boolean(11, 'a dropped bucket: no page crashes', 'renderer', not gone, gone)

    def damaged(self):
        """Damage in a file of one store ends in an error, never in an empty store."""
        page = self.urls[2]
        for writer in ('page-cookie', 'page-local', 'page-idb', 'page-bucket'):
            name = writer.split('-')[1]
            original, value = self.profile('damaged-'+name), f'{MARK}_intact'
            self.phase(f'damage-{name}-empty', 'data-create', original, self.steps(['open', ''], ['command', 'quit', 'quit']),
                       urls=[page, self.urls[1]])
            old = self.hashes(original)
            self.phase(f'damage-{name}-fill', 'data-open', original, self.steps(['open', ''], ['each', '', 'written', dict(
                only=[page], expression=f'writeOnce({json.dumps([writer])},{json.dumps(value)})')], ['command', 'quit', 'quit']),
                urls=[page, self.urls[1]])
            files = [file for file, digest in self.hashes(original).items() if old.get(file) != digest]
            # On a copy, because every run replaces some files.
            intact = shutil.copytree(original, self.root/('intact-copy-'+name))
            answer = self.damaged_run('intact-'+name, intact, page, writer)
            self.results.append(dict(row=10, case='control: the store before the damage', url=page, kind=name,
                                     ok=bool(answer) and set(answer) == {value}, expected=value, found=answer))
            outcomes = {}
            for number, file in enumerate(spread(files, DAMAGED_FILES)):
                way, run = WAYS[number % 3], f'damaged-{name}-{number}'
                copy = self.root/run
                shutil.copytree(original, copy)
                damage(copy/file, way)
                broken = (copy/file).read_bytes() if (copy/file).exists() else None
                found = self.damaged_run(run, copy, page, writer)
                self.closed_with_error(run, file, name)
                end = outcome(found, value, self.event(run, 'unlocked'))
                outcomes[end] = outcomes.get(end, 0)+1
                self.results.append(dict(row=10, case='a file is '+way, url=file, kind=name, ok=end != 'empty', expected=value, found=found))
                if end not in ('unharmed', 'empty'):
                    # Nobody repaired the file by starting it afresh, so putting it back restores the site.
                    now = (copy/file).read_bytes() if (copy/file).exists() else None
                    self.results.append(dict(row=10, case='a damaged file is left alone', url=file, kind=name, ok=now == broken,
                                             expected=True, found=now == broken))
                    if outcomes[end] <= 2:
                        (copy/file).parent.mkdir(parents=True, exist_ok=True)
                        shutil.copy2(original/file, copy/file)
                        found = self.damaged_run(run+'-restored', copy, page, writer)
                        self.results.append(dict(row=10, case='nothing is lost once the file is back', url=file, kind=name,
                                                 ok=bool(found) and set(found) == {value}, expected=value, found=found))
                shutil.rmtree(copy)
            self.reports.append(f'damage {name}: {len(files)} files, {outcomes}')
            self.boolean(10, 'control: damage behind the password is noticed', name, outcomes.get('error'), outcomes)
        # The files that the page of the last store changed are those of its site and a few of the profile.
        folder = self.site_folder(files)
        self.damaged_while_navigating(original, page, folder)
        self.started_again(original, page, folder)

    @staticmethod
    def site_folder(files):
        """The folder with most of these files. Each site has one of its own."""
        folders = [str(Path(file).parent) for file in files]
        return max(sorted(set(folders)), key=folders.count)

    def damaged_while_navigating(self, original, page, folder):
        """Pages of two sites commit one document after the other. Damage of one site comes in between, so a commit
        is always near. Its page ends and cannot be opened again; the other one goes on to its last document."""
        other, lost = self.urls[1], urlsplit(page).hostname
        for number in range(MOVING_RUNS):
            run, copy = f'moving-{number}', self.root/f'moving-{number}'
            shutil.copytree(original, copy)
            WriterHandler.on_move[run] = damage_after(MOVES_BEFORE_DAMAGE, copy/folder)
            try:
                self.phase(run, 'data-damaged', copy, None, urls=[f'{url}moving?run={run}' for url in (page, other)])
            finally:
                del WriterHandler.on_move[run]
            events = self.events(run)
            self.boolean(10, 'damage while pages navigate ends the pages of that site only', run,
                         refused_hosts(events.get('load-error', ())) == {lost} and 'closed' not in events, events.get('load-error'))
            self.boolean(10, 'the profile goes on and locks without an error', run,
                         [event['result'] for event in events.get('locked', ())] == [0], events.get('locked'))
            gone = events.get('renderer-gone')
            self.boolean(10, 'no page is ended as hostile meanwhile', run, not gone, gone)
            shutil.rmtree(copy, ignore_errors=True)  # A last request may still be at it.

    def started_again(self, original, page, folder):
        """The user deletes a damaged site. In the same run it opens as a new one, and the other site keeps everything."""
        copy, run, other = self.root/'started-again', 'started-again', self.urls[1]
        shutil.copytree(original, copy)
        value, mine = f'{MARK}_fresh', writers(page, ('page',))
        self.phase(run+'-seed', 'data-open', copy, self.steps(['open', ''], ['each', '', 'written', dict(
            only=[other], expression=f'writeOnce({json.dumps(mine)},{json.dumps(value)})')], ['command', 'finish', 'locked']),
            urls=[page, other])
        damage_all(copy/folder)
        table = lambda url, name: f"{url}damaged?writer={','.join(mine)}&run={name}"
        self.phase(run, 'data-damaged', copy, None, urls=[table(page, run), table(other, run)],
                   env=dict(ALLOY_ENCRYPTED_RESET=table(page, run+'-new')))
        events = self.events(run)
        self.boolean(10, 'a damaged site is refused until it is deleted', run,
                     refused_hosts(events.get('load-error', ())) == {urlsplit(page).hostname}, events.get('load-error'))
        with WriterHandler.lock:
            before, after = (list(WriterHandler.reports.get(name, ())) for name in (run, run+'-new'))
        self.boolean(10, 'the other site has everything beside the damaged one', run,
                     [table['values'] for table in before if table['host'] == urlsplit(other).hostname] == [dict.fromkeys(mine, value)], before)
        self.boolean(10, 'a deleted damaged site opens as a new one', run,
                     [table['values'] for table in after] == [dict.fromkeys(mine)], after)
        got = self.phase(run+'-later', 'data-open', copy, self.steps(['open', ''],
            ['each', '', 'fresh', dict(only=[page], expression=f'writeOnce({json.dumps(mine)},{json.dumps(value)})')],
            ['command', 'finish', 'locked']), urls=[page, other])
        got = self.phase(run+'-kept', 'data-open', copy, self.steps(['open', ''],
            ['each', '', 'left', dict(expression=f'readWriters({json.dumps(mine)})')], ['command', 'finish', 'locked']), urls=[page, other])
        self.results += self.values(10, 'both sites keep their data after that', got['left'], value)

    def each_file(self):
        """Every file of a small profile, one after the other. Damage in it costs nothing, exactly one site, or the
        profile, and the other sites have everything."""
        sites, value = [self.urls[2], self.urls[1], self.urls[3]], f'{MARK}_intact'
        mine, hosts = writers(sites[0], ('page',)), [urlsplit(url).hostname for url in sites]
        original = self.profile('each-file')
        self.phase('each-file-fill', 'data-create', original, self.steps(['open', ''], ['each', '', 'written', dict(
            expression=f'writeOnce({json.dumps(mine)},{json.dumps(value)})')], ['command', 'finish', 'locked']), urls=sites)

        def look(run, profile):
            self.phase(run, 'data-damaged', profile, None,
                       urls=[f"{url}damaged?writer={','.join(mine)}&run={run}" for url in sites])
            with WriterHandler.lock:
                found = list(WriterHandler.reports.get(run, ()))
            return each_file_end(found, hosts, value, self.events(run)), found
        end, found = look('each-file-intact', shutil.copytree(original, self.root/'each-file-intact-copy'))
        self.results.append(dict(row=10, case='control: the profile before the damage', url='', kind='each-file',
                                 ok=end == FINE, expected=FINE, found=found if end != FINE else end))
        ends, restored, files = {}, 0, sorted(self.hashes(original))
        for number, file in enumerate(files):
            way, run, copy = WAYS[number % 3], f'each-file-{number}', self.root/f'each-file-{number}'
            shutil.copytree(original, copy)
            damage(copy/file, way)
            folder = Path(file).parent
            before = {name:digest for name, digest in self.hashes(copy).items() if Path(name).parent == folder}
            end, found = look(run, copy)
            ends[end] = ends.get(end, 0)+1
            self.results.append(dict(row=10, case='every file: '+way, url=file, kind='each-file',
                                     ok=end in (FINE, SITE_LOST, PROFILE_REFUSED), expected='fine, one site or refused',
                                     found=end if end in (FINE, SITE_LOST, PROFILE_REFUSED) else [end, found]))
            if end == SITE_LOST:
                after = {name:digest for name, digest in self.hashes(copy).items() if Path(name).parent == folder}
                self.results.append(dict(row=10, case='the files of a lost site stay as they are', url=file, kind='each-file',
                                         ok=after == before, expected=True, found=after == before))
                if restored < RESTORED:
                    restored += 1
                    shutil.copy2(original/file, copy/file)
                    end, found = look(run+'-restored', copy)
                    self.results.append(dict(row=10, case='a lost site is back once its file is', url=file, kind='each-file',
                                             ok=end == FINE, expected=FINE, found=end if end == FINE else [end, found]))
            shutil.rmtree(copy)
        self.reports.append(f'each file: {len(files)} files, {ends}')
        for end in (SITE_LOST, PROFILE_REFUSED):
            self.boolean(10, 'control: some files cost '+end, 'each-file', ends.get(end), ends)

    def which(self, profile):
        """Which of PASSWORDS opens this profile; 0 for none and 3 for both."""
        told = subprocess.run([str(self.out/'alloy_profile_cpp_consumer'), '--which', str(profile)], capture_output=True, text=True,
                              timeout=60, env=dict(os.environ, LD_LIBRARY_PATH=str(self.out)))
        found = re.search(r'^OPENS ([0-3])$', told.stdout, re.M)
        assert told.returncode == 0 and found, told.stdout+told.stderr
        if held := re.search(r'^HELD (\d+)$', told.stdout, re.M):
            self.reports.append(f'{profile.name}: still held by the killed process, {held[1]} looks')
        return int(found[1])

    def password(self):
        """The password changes while every store is written, a download runs, the process dies or the profile locks."""
        profile, target = self.profile('password'), self.root/'download.bin'
        env = lambda now: dict(ALLOY_ENCRYPTED_PASSWORD=PASSWORDS[now], ALLOY_ENCRYPTED_NEXT=PASSWORDS[3-now],
                               ALLOY_ENCRYPTED_DOWNLOAD=str(target))
        WriterHandler.rest_of_download.clear()
        self.phase('password-change', 'data-create', profile, self.steps(['open', ''], ['seed', 'kept', 'seeded'], self.write('change'),
            ['each', '', None, dict(only=[self.urls[0]], expression=START_DOWNLOAD)], ['event', 'download-started'],
            ['command', 'change-password', 'password-change'],
            ['event', 'password-change-state'], self.wait('change'), ['request', self.server+'rest-of-download'],
            ['event', 'download-ended'], ['command', 'finish', 'locked']), env=env(1))
        told, state, ended = (self.event('password-change', name) for name in
                              ('password-change', 'password-change-state', 'download-ended'))
        self.boolean(12, 'the password changes below open pages', 'password', told['result'] == CHANGED, told)
        self.boolean(12, 'the state says nothing of the change', 'state', state['unlocked'] and state['looks'] > 0, state)
        self.boolean(12, 'a download goes on meanwhile', 'download',
                     ended['complete'] and target.read_bytes() == DOWNLOAD, ended)
        self.boolean(12, 'only the new password opens the profile', 'password', self.which(profile) == 2)
        self.reports.append(f"password: changed after {told['milliseconds']} ms while everything writes")
        got = self.phase('password-relock', 'data-open', profile, self.steps(['open', ''], ['read', '', 'static'], self.look('left'),
            self.write('changeback'), ['command', 'change-password', 'password-change'], ['relock'], self.look('relocked'),
            self.write('begin'), ['command', 'finish', 'locked']), env=env(2))
        self.results += compare(12, 'data at rest after a change', kept(same(self.urls, 'kept')), got['static'], AT_REST)
        self.results += judge(12, 'everything that was written during a change', self.urls, got['left'], self.acks(), 'change')
        self.results += judge(12, 'the same after a lock in one process', self.urls, got['relocked'], self.acks(), 'changeback')
        now, before, tag, killed = 1, None, 'begin', False
        self.boolean(12, 'only the new password opens the profile', 'password', self.which(profile) == now)
        for name, end in ((f'password-kill-{pause}', [['command', 'change-password'], ['sleep', pause]]) for pause in CHANGE_KILLS):
            got = self.phase(name, 'data-open', profile, self.steps(['open', ''], self.look('left'), self.write(name), end),
                             kill=True, env=env(now))
            self.results += judge(12, 'every site after a change that was killed' if killed else 'after a lock', self.urls, got['left'],
                                  self.acks(), tag, before, killed=killed)
            before, tag, killed, opens = got['left'], name, True, self.which(profile)
            told = self.event(name, 'password-change')
            # The page that gives the command may not have been heard yet, so either can be right.
            self.boolean(12, 'exactly one password opens after a kill', 'password',
                         opens == 3-now if told and told['result'] == CHANGED else opens in PASSWORDS, [told, now, opens])
            self.reports.append(f"{name}: {'changed' if opens != now else 'not changed'}, {'answered' if told else 'no answer'}")
            now = opens if opens in PASSWORDS else now
        for ending, moment in CHANGE_LOCKS:
            name = f'password-{ending}-{moment}'
            got = self.phase(name, 'data-open', profile, self.steps(['open', ''], self.look('left'), self.write(name),
                ['command', f'change-password-and-{ending}:{moment}', 'locked'], ['event', 'password-change']), env=env(now))
            self.results += judge(12, 'every site after a change that was killed' if killed else 'every site after a change and a lock',
                                  self.urls, got['left'], self.acks(), tag, before, killed=killed)
            before, tag, killed, opens = got['left'], name, False, self.which(profile)
            told = self.event(name, 'password-change')
            self.boolean(12, f'the answer names the password that opens, {ending} after {moment} ms', 'password',
                         change_agrees(told['result'], now, opens), [told, now, opens])
            self.reports.append(f"{name}: answer {told['result']} after {told['milliseconds']} ms")
            now = opens if opens in PASSWORDS else now
        got = self.phase('password-after', 'data-open', profile, self.steps(['open', ''], self.look('left'), ['read', '', 'static'],
            ['command', 'finish', 'locked']), env=env(now))
        self.results += judge(12, 'every site after a change and a lock', self.urls, got['left'], self.acks(), tag)
        self.results += compare(12, 'data at rest after all of them', kept(same(self.urls, 'kept')), got['static'], AT_REST)

    def closed_with_error(self, run, file, name):
        """Whether the profile closed by itself. It then has to say why."""
        closed = self.event(run, 'closed')
        if closed:
            self.results.append(dict(row=10, case='a profile that closes by itself reports an error', url=file, kind=name,
                                     ok=closed['result'] in DAMAGE_RESULTS, expected='I/O or integrity', found=closed['result']))
        return bool(closed)

    def damaged_run(self, run, profile, page, writer):
        """What a page reads from a damaged profile; nothing when the profile closes first."""
        address = f'{page}damaged?writer={writer}&run={run}'
        self.phase(run, 'data-damaged', profile, None, urls=[address, address])
        with WriterHandler.lock:
            return list(WriterHandler.reports.get(run, ()))

    def full(self):
        """A full disk refuses new data, keeps old data, and does not close the profile."""
        disk = self.root/'small-disk'
        disk.mkdir()
        subprocess.run(['sudo', '-n', 'mount', '-t', 'tmpfs', '-o', f'size=160m,mode=0700,uid={os.getuid()},gid={os.getgid()}',
                        'alloy-small-disk', str(disk)], check=True, timeout=30)
        try:
            profile = disk/'profile'
            self.phase('full-before', 'data-create', profile, self.steps(['open', ''], ['seed', 'early', 'seeded'], ['command', 'quit', 'quit']))
            got = self.phase('full', 'data-open', profile, self.steps(['open', ''], ['read', '', 'before'],
                ['fill', str(disk), None, dict(leave=20 << 20)],
                ['each', '', 'refused', dict(expression="putRecord('sdmark_refused','relaxed').then(()=>'no error',error=>error.name)")],
                ['read', '', 'full'], ['command', 'delete', 'deleted'], ['empty', str(disk)],
                ['each', '', 'later', dict(only=self.others, expression="seed('later')")], ['command', 'finish', 'locked']))
            self.results += compare(9, 'before the disk is full', kept(same(self.urls, 'early')), got['before'])
            for url, answer in got['refused'].items():
                self.results.append(dict(row=9, case='a write on a full disk is refused', url=url, kind='idb',
                                         ok=answer != 'no error', expected='an error', found=answer))
            self.results += compare(9, 'old data on a full disk', kept(same(self.urls, 'early')), got['full'])
            got = self.phase('full-after', 'data-open', profile, self.steps(['open', ''], ['read', '', 'after'], ['command', 'finish', 'locked']))
            self.results += compare(9, 'a site deleted on a full disk', {url:None for url in self.first}, got['after'])
            self.results += compare(9, 'new data once there is room', kept(same(self.others, 'later')), got['after'])
            self.scan(profile)
        finally:
            subprocess.run(['sudo', '-n', 'umount', str(disk)], check=True, timeout=30)

    def many(self):
        """Unlock and close times with many sites. They are reported and not judged."""
        profile, port = self.profile('many'), urlsplit(self.urls[1]).port
        sites = [f'https://many{number:03d}.test:{port}/' for number in range(MANY)]
        mine = writers(sites[0], ('page',))
        write = lambda value: f'writeOnce({json.dumps(mine)},{json.dumps(value)})'
        options = dict(urls=sites[:8], hosts=('many*.test',))
        self.phase('many-create', 'data-create', profile, self.steps(['open', ''], ['visit', write(MARK+'_many'), None, dict(sites=sites)],
            ['command', 'quit', 'quit']), **options)
        got = self.phase('many-idle', 'data-measured', profile, self.steps(['open', ''], ['records', '', 'records'],
            ['each', '', 'first', dict(expression=f'readWriters({json.dumps(mine)})')], ['command', 'finish', 'locked']), **options)
        self.boolean(1, f'{MANY} sites are listed', 'records', len(got['records']) == MANY, len(got['records']))
        for url, found in got['first'].items():
            self.results += self.values(1, f'one of {MANY} sites', {url:found}, MARK+'_many')
        for changed in CHANGED_SITES:
            self.phase(f'many-changed-{changed}', 'data-measured', profile, self.steps(['open', ''],
                ['visit', write(f'{MARK}_changed_{changed}'), None, dict(sites=sites[-changed:])], ['command', 'finish', 'locked']), **options)
        for name in ('many-idle', *(f'many-changed-{changed}' for changed in CHANGED_SITES)):
            unlocked, locked = (self.event(name, event) for event in ('unlocked', 'locked'))
            self.reports.append('{}: unlock {} ms, lock {} ms{}'.format(name, unlocked['milliseconds'], locked['milliseconds'],
                ' and it gave up, result '+str(locked['result']) if locked['result'] else ''))
        self.reports.append('many: {} files, {} KiB'.format(*[sum(values) for values in zip(*(
            (1, file.stat().st_size >> 10) for file in profile.rglob('*') if file.is_file()))]))

    def scan(self, *roots):
        words = [MARK, 'many0', 'epsilon.test', *(host for host in site_data.HOSTS if host not in ('localhost', '127.0.0.1'))]
        for root in roots:
            matches = plaintext_matches(root, words)
            self.boolean(5, 'no plaintext', 'files', not matches, matches[:20])


GROUPS = {'writing': Whole.writing, 'decay': Whole.decay, 'session': Whole.session, 'embedded': Whole.embedded,
          'memory': Whole.memory, 'dropped': Whole.dropped, 'last-moment': Whole.last_moment, 'password': Whole.password,
          'damaged': Whole.damaged, 'each-file': Whole.each_file, 'full': Whole.full, 'many': Whole.many}


def run(out, evidence, profile_hashes, groups=None):
    """Run the groups and return the failed results. One that cannot finish does not hide the others."""
    whole = Whole(out, evidence, profile_hashes)
    try:
        for name in groups or GROUPS:
            try:
                GROUPS[name](whole)
            except (AssertionError, subprocess.SubprocessError) as error:
                whole.boolean(0, 'group '+name+' finishes', 'run', False, str(error)[-2000:])
                print('FAIL site-data-whole group '+name+': '+str(error)[-600:], flush=True)
        whole.scan(*whole.profiles, *whole.roots)
        whole.boolean(6, 'no request of a page is lost', 'network', not WriterHandler.lost, WriterHandler.lost[:20])
    finally:
        for server in whole.servers:
            server.shutdown()
            server.server_close()
        (evidence/'site-data-whole-results.json').write_text(json.dumps(dict(results=whole.results, reports=whole.reports,
                                                                             acks=whole.acks()), indent=1)+'\n')
        for line in summarize(whole.results):
            print('{} site-data-whole row {row} {case}: {kind} {passed}/{total}'.format(
                'PASS' if line['passed'] == line['total'] else 'FAIL', **line), flush=True)
        for line in whole.reports:
            print('REPORT '+line, flush=True)
    return [result for result in whole.results if not result['ok']]
