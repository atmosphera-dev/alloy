# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Loopback consumer fixtures; observations contain only synthetic test data."""
from contextlib import contextmanager
import array
import functools
import http.server
import json
from pathlib import Path
import re
import subprocess
import ssl
import socket
import tempfile
import threading
from urllib.parse import parse_qs, urlsplit

from probe_blocking import TRACKERS


class FixtureServer(http.server.ThreadingHTTPServer):
    tls_context = None

    def finish_request(self, request, client_address):
        if self.tls_context is None:
            return super().finish_request(request, client_address)
        # finish_request runs in the request worker, never in accept(). An idle
        # TCP client cannot stall other clients or the server's shutdown loop.
        with self.tls_context.wrap_socket(request, server_side=True,
                                         do_handshake_on_connect=False) as tls:
            tls.settimeout(10)
            try:
                tls.do_handshake()
            except (ssl.SSLError, TimeoutError, ConnectionError):
                # Incomplete/abandoned TLS is local to this request worker.
                return
            super().finish_request(tls, client_address)


def loopback_socket(port):
    """Bind a privileged port, such as the original tracker URLs' HTTPS one,
    without a root browser.

    This assigned-VM helper only binds loopback and transfers the socket. It
    changes no network configuration, services, executables or capabilities.
    """
    channel, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    code = '''import array,socket,sys
control=socket.socket(fileno=0)
listener=socket.socket()
listener.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1)
listener.bind(('127.0.0.1',int(sys.argv[1])))
control.sendmsg([b'bound'],[(socket.SOL_SOCKET,socket.SCM_RIGHTS,array.array('i',[listener.fileno()]))])
'''
    helper = subprocess.Popen(['sudo', '-n', 'python3', '-c', code, str(port)], stdin=child,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    child.close()
    try:
        channel.settimeout(15)
        message, controls, flags, address = channel.recvmsg(32, socket.CMSG_SPACE(array.array('i').itemsize))
        stdout, stderr = helper.communicate(timeout=15)
        handles = array.array('i')
        for level, kind, value in controls:
            if level == socket.SOL_SOCKET and kind == socket.SCM_RIGHTS:
                handles.frombytes(value)
        assert helper.returncode == 0 and message == b'bound' and len(handles) == 1, stderr.decode()
        return socket.socket(fileno=handles[0])
    finally:
        channel.close()


def tracker_https_socket():
    return loopback_socket(443)


class Gate:
    """One held response: the test sees the request arrive and decides when it goes on."""
    def __init__(self):
        self.reached = threading.Event()
        self.release = threading.Event()


MEDIA = {  # What ffmpeg makes each file of, and the type that the server gives it.
    'film.webm': ('video/webm', ('-c:v', 'libvpx', '-c:a', 'libopus')),
    'film.mp4': ('video/mp4', ('-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-c:a', 'aac', '-movflags', '+faststart')),
    'sound.mp3': ('audio/mpeg', ('-vn', '-c:a', 'libmp3lame')),
    'picture.png': ('image/png', ('-an', '-frames:v', '1')),
    'paper.pdf': ('application/pdf', None),
}
PDF = (b'%PDF-1.4\n1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj\n2 0 obj<</Type/Pages/Kids[3 0 R]/Count 1>>endobj\n'
       b'3 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 200 200]>>endobj\ntrailer<</Root 1 0 R>>\n%%EOF\n')


@functools.cache
def media_file(name):
    """Two seconds of a test picture and a tone, or a paper."""
    if name == 'paper.pdf':
        return PDF
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / name
        subprocess.run(['ffmpeg', '-hide_banner', '-v', 'error', '-nostdin',
                        '-f', 'lavfi', '-i', 'testsrc=size=320x240:rate=25:duration=2',
                        '-f', 'lavfi', '-i', 'sine=frequency=440:duration=2', *MEDIA[name][1], str(path)],
                       check=True, timeout=60)
        return path.read_bytes()


def history_page(name):
    """A cacheable page that names itself, and says when it is a cached restore."""
    return (f'<!doctype html><title>{name}</title><script src="/asset/{name}.js"></script><script>'
            f"onpageshow=event=>{{if(event.persisted)document.title='RESTORED_{name}'}};"
            '</script>').encode()


FRAME_PAGE = b'''<!doctype html><title>FRAME_PENDING</title>
<style>html,body{height:100%;margin:0}iframe{pointer-events:none}</style>
<iframe src="/title/ONE"></iframe><script>
const frame=document.querySelector('iframe');let reports=0;
frame.onload=()=>{document.title='FRAME_'+frame.contentDocument.title;
fetch('/page-title/'+(++reports)+'/'+document.title)};
onclick=()=>frame.src='/title/TWO';
</script>'''
HASH_PAGE = b'''<!doctype html><title>HASH_TOP</title><script>
let reports=0;
onhashchange=()=>{document.title=location.hash?'HASH_PART':'HASH_TOP';
fetch('/page-title/'+(++reports)+'/'+document.title)};
</script>'''
PUSH_PAGE = b'''<!doctype html><title>PUSH_PENDING</title>
<style>html,body{height:100%;margin:0}</style><script>
onload=()=>setTimeout(()=>{history.pushState(null,'','#pushed');document.title='PUSHED'});
onclick=()=>document.title='CLICKED';
</script>'''
POST_FORM = b'''<!doctype html><title>POST_FORM</title>
<form method="post" action="/post-result"><input name="value" value="one"></form>
<script>onload=()=>setTimeout(()=>document.forms[0].submit())</script>'''


class Fixtures:
    def __init__(self, repo: Path, tls_root=None, tracker_https=False):
        self.repo = repo
        self.certificate = None
        self.scheme = 'https' if tls_root is not None else 'http'
        self.tracker_https = tracker_https
        self.requests = []
        self.protocol_errors = []
        self.navigation_waiting = threading.Event()
        self.navigation_release = threading.Event()
        self.gates = {}
        self.lock = threading.Lock()
        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def log_error(self, message, *args):
                with outer.lock:
                    outer.protocol_errors.append({
                        'message': message % args,
                        'tls_on_plain_http': self.raw_requestline.startswith(b'\x16\x03'),
                    })

            def do_POST(self):
                self.rfile.read(int(self.headers.get('Content-Length', 0)))
                with outer.lock:
                    outer.requests.append({'host': self.headers.get('Host'),
                                           'path': self.path, 'method': 'POST'})
                self.reply(b'<!doctype html><title>POST_RESULT</title>')

            def reply(self, body, content_type='text/html; charset=utf-8', cache='no-store',
                      status=200):
                self.send_response(status)
                self.send_header('Content-Type', content_type)
                self.send_header('Cache-Control', cache)
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def reply_in_two_parts(self, first, gate):
                self.send_response(200)
                self.send_header('Content-Type', 'text/html; charset=utf-8')
                self.send_header('Cache-Control', 'no-store')
                self.send_header('Connection', 'close')
                self.end_headers()
                self.wfile.write(first)
                self.wfile.flush()
                gate.reached.set()
                gate.release.wait()
                try:
                    self.wfile.write(b'<p>end</p>')
                except (BrokenPipeError, ConnectionResetError):
                    pass  # The page stopped loading, which is what these fixtures test.

            def reply_media(self, name, asked, gate):
                """A file that is opened directly. Chromium asks for it once for the page and once more for the player.

                ?ranges: the server can send parts. ?attachment: it is a download. ?status: the server's error.
                ?player=hold|break: the answer to the player waits for the gate, or its connection breaks."""
                kind, body = MEDIA[name][0], media_file(name)
                asked_part = re.fullmatch(r'bytes=(\d+)-(\d*)', self.headers.get('Range', ''))
                of_player = asked_part is not None
                status = int(asked.get('status', ['200'])[0])
                self.close_connection = True
                if of_player and asked.get('player') == ['hold']:
                    gate.reached.set()
                    gate.release.wait()
                first, end = 0, len(body)
                if of_player and 'ranges' in asked and status == 200:
                    first, end = int(asked_part[1]), int(asked_part[2] or end - 1) + 1
                    status = 206
                try:
                    self.send_response(status)
                    self.send_header('Content-Type', kind)
                    self.send_header('Cache-Control', 'no-store')
                    self.send_header('Content-Length', str(end - first))
                    self.send_header('Accept-Ranges', 'bytes' if 'ranges' in asked else 'none')
                    if status == 206:
                        self.send_header('Content-Range', f'bytes {first}-{end - 1}/{len(body)}')
                    if 'attachment' in asked:
                        self.send_header('Content-Disposition', f'attachment; filename="{name}"')
                    self.end_headers()
                    broken = of_player and asked.get('player') == ['break']
                    self.wfile.write(body[first:first + 100 if broken else end])
                except (BrokenPipeError, ConnectionResetError):
                    pass  # Chromium drops the request of the page, and the player asks for parts as it needs them.

            def do_GET(self):
                with outer.lock:
                    outer.requests.append({'host': self.headers.get('Host'),
                                           'path': self.path})
                path = urlsplit(self.path).path
                content_type = 'text/html; charset=utf-8'
                cache = 'no-store'
                status = 200
                gate = outer.gates.get(path)
                if path.startswith('/slow-body/'):
                    return self.reply_in_two_parts(
                        b'<!doctype html><title>SLOW_BODY</title>', gate)
                if path.startswith('/stop-self/'):
                    return self.reply_in_two_parts(
                        b'<!doctype html><title>STOP_SELF</title><script>window.stop()</script>', gate)
                if path.startswith('/media/'):
                    return self.reply_media(path.removeprefix('/media/'), parse_qs(urlsplit(self.path).query, keep_blank_values=True), gate)
                if gate is not None:
                    gate.reached.set()
                    gate.release.wait()
                if path == '/smoke':
                    body = (repo / 'tools/testdata/smoke/index.html').read_bytes()
                elif path.startswith('/title/'):
                    title = path.removeprefix('/title/')
                    body = ('<!doctype html><title>' + title + '</title>').encode()
                elif path.startswith('/fresh/'):
                    # Chromium only keeps pages with status 200 in its back-forward cache.
                    status = 203
                    body = f'<!doctype html><title>{path.removeprefix("/fresh/")}</title>'.encode()
                elif path.startswith('/history/'):
                    body = history_page(path.removeprefix('/history/'))
                    cache = 'max-age=600'
                elif path.startswith('/asset/'):
                    content_type = 'application/javascript'
                    body = b'window.assetLoaded=true;'
                    cache = 'max-age=600'
                elif path == '/media-frame':
                    body = b'<!doctype html><title>MEDIA_FRAME</title><iframe src="/media/film.webm"></iframe>'
                elif path == '/frame-page':
                    body = FRAME_PAGE
                elif path == '/hash-page':
                    body = HASH_PAGE
                elif path.startswith('/page-title/'):
                    body = b''  # The page itself says which title it has now.
                elif path == '/push-page':
                    body = PUSH_PAGE
                elif path == '/post-form':
                    body = POST_FORM
                elif path == '/set-cookie':
                    body = b'''<!doctype html><script>document.cookie='alloy_session=one; path=/';
document.title=document.cookie.includes('alloy_session=one')?'COOKIE_SET':'COOKIE_REFUSED';</script>'''
                elif path == '/cookie':
                    body = b'''<!doctype html><script>document.title=
document.cookie.includes('alloy_session=one')?'COOKIE_PRESENT':'COOKIE_ABSENT';</script>'''
                elif path == '/pending-navigation':
                    outer.navigation_waiting.set()
                    if not outer.navigation_release.wait(30):
                        self.send_error(504)
                        return
                    body = b'<!doctype html><title>GPU_PENDING_COMPLETED</title>'
                elif path == '/hang-close':
                    body = b'''<!doctype html><title>CLOSE_HANDLER_READY</title><script>
onbeforeunload=()=>{fetch('/close-entered',{keepalive:true});while(true){}};
</script>'''
                elif path == '/close-entered':
                    body = b'entered'
                elif path == '/title-flood':
                    body = b'''<!doctype html><title>FLOOD_READY</title><script>
let count=0;setInterval(()=>document.title='FLOOD_'+(++count),0);
</script>'''
                elif path == '/query':
                    body = b"<!doctype html><script>document.title='QUERY:'+location.search;</script>"
                elif path == '/neutral.js':
                    content_type = 'application/javascript'
                    body = b'window.neutralExecuted=true;'
                elif path in [urlsplit(url).path for url in TRACKERS.values()]:
                    content_type = 'application/javascript'
                    body = b'window.trackerExecuted=true;'
                elif path == '/hiding':
                    # Two boxes with something of another site. The site's own picture follows the second one.
                    body = f'''<!doctype html><title>HIDING_PENDING</title><script>
let last;setInterval(()=>{{const left=[...document.querySelectorAll('[data-ad]')].filter(
each=>getComputedStyle(each).display!=='none').map(each=>each.dataset.ad).sort().join();
if(left!==last)document.title='HIDING:'+(last=left)+';'}},50);</script>
<p><b class=alloy-probe-ad data-ad=alone><iframe src="{list(TRACKERS.values())[0]}"></iframe></b></p>
<p><b class=alloy-probe-ad-beside data-ad=beside><iframe src="{list(TRACKERS.values())[0]}"></iframe></b><img src="/own.png"></p>
'''.encode()
                elif path == '/blocking':
                    urls = list(TRACKERS.values()) if outer.tracker_https else [
                        f'{outer.scheme}://{urlsplit(url).hostname}:{outer.port}{urlsplit(url).path}'
                        for url in TRACKERS.values()]
                    body = ('''<!doctype html><title>BLOCKING_PENDING</title><script>
window.neutralExecuted=false;window.trackerExecuted=false;
const load=url=>new Promise(resolve=>{const s=document.createElement('script');
s.src=url;s.onload=()=>resolve('load');s.onerror=()=>resolve('error');document.head.append(s)});
(async()=>{const neutral=await load('/neutral.js');const outcomes=await Promise.all(''' +
                            json.dumps(urls) + '''.map(load));
document.title='BLOCKING:'+JSON.stringify({neutral:neutral==='load'&&neutralExecuted,
outcomes,trackerExecuted:window.trackerExecuted});})();</script>''').encode()
                else:
                    self.send_error(404)
                    return
                try:
                    self.reply(body, content_type, cache, status)
                except (BrokenPipeError, ConnectionResetError):
                    if gate is None:
                        raise  # Only a held request may be abandoned by its page.

        if tracker_https:
            assert tls_root is not None
            listener = tracker_https_socket()
            self.server = FixtureServer(('127.0.0.1', 443), Handler,
                                                         bind_and_activate=False)
            self.server.socket.close()
            self.server.socket = listener
            self.server.server_name = 'localhost'
            self.server.server_port = 443
            self.server.server_activate()
        else:
            self.server = FixtureServer(('127.0.0.1', 0), Handler)
        if tls_root is not None:
            tls_root.mkdir(mode=0o700)
            self.certificate = tls_root / 'certificate.pem'
            key = tls_root / 'fixture-key.pem'
            domains = sorted({urlsplit(url).hostname for url in TRACKERS.values()})
            names = ','.join(['IP:127.0.0.1'] + ['DNS:' + host for host in domains])
            with (tls_root / 'certificate.log').open('x') as log:
                subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes',
                    '-sha256', '-days', '1', '-subj', '/CN=Alloy loopback fixture',
                    '-addext', 'subjectAltName=' + names,
                    '-keyout', str(key), '-out', str(self.certificate)],
                    stdout=log, stderr=subprocess.STDOUT, check=True, timeout=30)
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.load_cert_chain(self.certificate, key)
            self.server.tls_context = context
        self.port = self.server.server_port
        self.base = f'{self.scheme}://127.0.0.1:{self.port}'
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)

    def __enter__(self):
        self.thread.start()
        return self

    def hold(self, path):
        """Hold the next responses to |path| until the returned gate is released."""
        gate = self.gates[path] = Gate()
        return gate

    def count(self, path, method='GET'):
        with self.lock:
            return sum(row['path'] == path and row.get('method', 'GET') == method
                       for row in self.requests)

    def __exit__(self, *args):
        self.navigation_release.set()
        for gate in self.gates.values():
            gate.release.set()
        self.server.shutdown()
        self.server.server_close()
        self.thread.join()


@contextmanager
def tracker_loopback_aliases():
    """Own-VM fixture only: make an unblocked tracker actually load locally.

    This is not a product resolver, external request, legacy-helper invocation
    or a source/verification-gate change. Restore exactly our block on exit.
    """
    domains = sorted({urlsplit(url).hostname for url in TRACKERS.values()})
    marker = '# alloy-gm-m1-loopback-fixture'
    block = '127.0.0.1 ' + ' '.join(domains) + ' ' + marker + '\n'
    script = '''from pathlib import Path
import sys
p=Path('/etc/hosts'); text=p.read_text(); block=sys.argv[2]
if sys.argv[1]=='add':
    assert sys.argv[3] not in text
    p.write_text(text+('' if text.endswith('\\n') else '\\n')+block)
else:
    assert text.count(block)==1
    p.write_text(text.replace(block,''))
'''
    subprocess.run(['sudo', '-n', 'python3', '-c', script, 'add', block, marker], check=True)
    try:
        yield
    finally:
        subprocess.run(['sudo', '-n', 'python3', '-c', script, 'remove', block, marker], check=True)
