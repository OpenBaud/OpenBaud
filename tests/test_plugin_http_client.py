#!/usr/bin/env python3
"""Native HTTP client. Independent HTTP/1.1 peer on the test host's private IP."""
import argparse
import http.server
import ipaddress
import json
import os
import pathlib
import secrets
import socket
import ssl
import struct
import subprocess
import tempfile
import threading
import time
import urllib.parse
import zlib

from test_secure_mqtt import create_ca, issue

ROOT = pathlib.Path(__file__).resolve().parents[1]


class Peer(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *args):
        pass

    def handle_request(self):
        data = self.rfile.read(int(self.headers.get('Content-Length', 0)))
        url = urllib.parse.urlsplit(self.path)
        log = self.server.requests
        log.append((self.command, url, self.headers, data))
        status, payload = 200, b'{"code":0}'
        if url.path == '/read':
            payload = b'{"code":0,"data":[{"k":12600,"b":true}],"ts":1735689600000}'
        if url.path == '/denied':
            payload = b'{"code":false}'
        if url.path == '/empty':
            status, payload = 204, b''
        if url.path == '/invalid':
            payload = b'{"code":0,"code":1}'
        if url.path == '/redirect':
            status = 302
        if url.path == '/large':
            payload = b'[' + b' ' * 65536 + b']'
        if url.path == '/slow':
            time.sleep(1)
        if url.path == '/pause':
            time.sleep(2)
        if url.path == '/partial' and sum(item[1].path == url.path for item in log)==1:
            payload=b'{"data":[{"k":12600}]}'
        elif url.path == '/partial':
            payload=b'{"data":[{"k":12600,"b":true}]}'
        if url.path in ('/wide','/wide2') and sum(item[1].path==url.path for item in log)==1:
            payload=b'{"p":-123.45678901234567}'
        elif url.path in ('/wide','/wide2'):
            payload=b'{"p":12600}'
        if url.path == '/recovery' and sum(item[1].path==url.path for item in log)==2:
            time.sleep(1.8)
        if url.path == '/business' and sum(item[1].path==url.path for item in log)==2:
            payload=b'{"code":-1}'
        if url.path == '/late' and sum(item[1].path==url.path for item in log)==1:
            time.sleep(2.4)
            status=503
        if url.path == '/medium':
            time.sleep(.8)
        if url.path == '/inflight' and sum(item[1].path==url.path for item in log)==3:
            self.server.release.wait(5)
        if url.path == '/offline' and not self.server.online:
            status = 503
        if url.path == '/retry' and sum(item[1].path == '/retry' for item in log) == 1:
            status = 429
        status = getattr(self.server,'failures',{}).get(url.path,status)
        self.send_response(status)
        if status == 302:
            self.send_header('Location', '/other')
        if status == 429:
            self.send_header('Retry-After', '120' if url.path=='/resolve-limit' else '2')
        self.send_header('Content-Type', 'application/json')
        if url.path == '/read':
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            for part in (payload[:4], payload[4:], b''):
                self.wfile.write(b'%x\r\n'%len(part) + part + b'\r\n')
        else:
            self.send_header('Content-Length', str(len(payload)))
            try:
                self.end_headers()
                self.wfile.write(payload)
            except OSError:
                pass

    do_GET = do_POST = do_PUT = do_PATCH = handle_request


def run(fixture, home, addr):
    ca, key = create_ca(home, 'HttpTestRoot')
    leaf, private = issue(home, 'peer', ca, key, san='IP:'+addr)
    other, _ = create_ca(home, 'WrongRoot')
    peer = http.server.ThreadingHTTPServer((addr, 0), Peer)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(leaf, private)
    peer.socket = ctx.wrap_socket(peer.socket, server_side=True)
    peer.requests = []
    peer.failures = {}
    threading.Thread(target=peer.serve_forever, daemon=True).start()
    proc = subprocess.Popen([str(fixture)], text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            env=dict(os.environ, GW_PLUGIN_HOME=str(home)))
    token = secrets.token_hex(16)
    common = dict(baseUrl='https://%s:%d' % peer.server_address, caCertificate=ca.read_text(),
                  allowPrivate=True, auth='bearer', password=token)
    base = dict(key='report', name='test', method='POST', path='/send', template='{"v":1}', interval=60)
    checks = [dict(path='code', equals=0)]

    def request(action, **kw):
        proc.stdin.write(json.dumps(dict(action=action, **kw))+'\n')
        proc.stdin.flush()
        line = proc.stdout.readline()
        assert line and token not in line, (proc.poll(), action)
        return json.loads(line)

    def start(ident, rule, trial=True, **options):
        cfg = dict(common, reports=rule if isinstance(rule,list) else [rule], **options)
        return request('start', id=ident, native=dict(protocol='http-client'), plugin='http-test',
                       version='1.0.0', config=cfg, trial=trial, tools=[dict(name='read_status')])

    def wait(ident, condition=lambda x: x.get('phase') != 'running', seconds=6):
        deadline = time.monotonic()+seconds
        while time.monotonic() < deadline:
            result = request('inspect', id=ident)['result']
            if condition(result):
                return result
            time.sleep(.025)
        raise AssertionError(result)

    def trial(rule, success=True, **opts):
        res = start('trial-http', rule, httpRule=rule['key'], **opts)
        assert res['status'] == 0, res
        result = wait('trial-http')
        assert result['phase'] == ('trial_success' if success else 'trial_failed'), result
        assert not request('remove', id='trial-http')['status']
        return result['data']

    try:
        assert start('bad', dict(base, template='plain'))['status'] == 422
        assert start('bad', dict(base, headers=[dict(key='Host',value='x')]))['status'] == 422
        assert start('bad', dict(base, template='{"v":$'+'{unknown}}'))['status'] == 422
        assert start('bad', base, baseUrl='http://example.org')['status'] == 422
        assert start('bad', dict(base, manual='false'))['status'] == 422
        assert start('bad', dict(base, cache=True))['status'] == 422
        assert start('bad', dict(base, headers=[dict(key='Authorization',value='unsafe')]))['status'] == 422
        assert start('bad', dict(base, template='{"value":01}'))['status'] == 422
        assert start('bad', dict(base, template='{"v":1,"v":2}'))['status'] == 422
        assert start('bad', dict(base, path='//other.example.com/'))['status'] == 422
        trial(base, False, caCertificate=other.read_text())
        trial(base, False, allowPrivate=False)
        trial(base, False, baseUrl='https://127.0.0.1')
        blocked = trial(base, False, baseUrl='https://'+addr+':8080')
        assert '未获授权' in blocked['reports'][0]['error'], blocked
        trial(base, httpTest='connect')
        result = trial(base, httpTest='preview')
        assert 'Bearer ***' in str(result['preview']) and not peer.requests
        print('PASS invalid templates, headers, TLS trust, destination policy, connection only and masked offline preview')
        poll = dict(key='read', mode='poll', method='GET', path='/read', checks=checks, timePath='ts', interval=60)
        mappings = [dict(key='power', rule='read', path='data[0].k', type='float64', scale=.001),
                    dict(key='running', rule='read', path='data[0].b', type='bool')]
        assert not start('source', poll, trial=False, mappings=mappings)['status']
        result = wait('source',lambda x: x.get('data',{}).get('reports',[{}])[0].get('lastMs'))
        points = result['data']['channels']
        assert [p['value'] for p in points] == [12.6, True] and points[0]['timestampMs'] == 1735689600000, result
        push = dict(base, instanceId='source', points=['power','running'], path='/item/${arg.id}',
                    args=[dict(key='id',value='a/b')], query=[dict(key='test',value='中 &+'),dict(key='test',value='${power}')],
                    headers=[dict(key='X-Tenant',value='${secret.tenant}')],
                    template='{"d":[${power},${running}],"ts":${timestamp},"id":"${messageId}"}',checks=checks)
        slots = [dict(key='tenant',password=token)]
        trial(push, secrets=slots)
        method, url, headers, raw = peer.requests[-1]
        assert method == 'POST' and url.path == '/item/a%2Fb' and urllib.parse.parse_qs(url.query)=={'test':['中 &+','12.6']}
        assert headers.get('Authorization')=='Bearer '+token and headers.get('X-Tenant')==token
        assert headers.get('Content-Type') == 'application/json' and json.loads(raw)['d']==[12.6,True]
        print('PASS chunked HTTPS polling, real point lookup, typed JSON, path/query encoding and named credentials')
        trial(dict(base,method='PUT',path='/empty'))
        trial(dict(base,path='/basic'),auth='basic',username='device')
        assert peer.requests[-1][2].get('Authorization','').startswith('Basic ')
        trial(dict(poll,method='POST',template='{"read":["power"]}'),mappings=mappings)
        assert peer.requests[-1][0]=='POST' and json.loads(peer.requests[-1][3])=={'read':['power']}
        trial(dict(poll,method='POST',template='{}'),False,mappings=[dict(mappings[0],type='bool')])
        trial(dict(base,template='[{"id":"${arg.id}","name":"${secret}"}]',args=[dict(key='id',value='a"b')]))
        assert json.loads(peer.requests[-1][3])==[{'id':'a"b','name':token}]
        trial(dict(base,method='PATCH',path='/empty',checks=checks),False)
        trial(dict(base,path='/denied',checks=checks),False)
        for path in ['/redirect','/large','/invalid']:
            trial(dict(base,path=path),False)
        assert not any(req[1].path=='/other' for req in peer.requests)
        result = trial(dict(base,path='/slow'),False,timeoutMs=300)
        assert result['reports'][0]['result']=='unknown',result
        print('PASS empty, business rejection, duplicate keys, oversized response, redirect denied, unknown delivery')
        queued = dict(push,path='/retry',idempotent=True,cache=True)
        assert not start('cache', queued, trial=False, secrets=slots)['status']
        wait('cache',lambda x:x.get('data',{}).get('spool',{}).get('messages')==1)
        for f in (home/'spool').rglob('*'):
            if f.is_file(): assert token.encode() not in f.read_bytes()
        done = wait('cache',lambda x:x.get('data',{}).get('spool',{}).get('resent')==1)
        replayed = [item[3] for item in peer.requests if item[1].path=='/retry']
        assert len(replayed)==2 and replayed[0]==replayed[1] and not done['data']['spool']['messages'],done
        print('PASS rate-limit, credential-free spool and idempotent replay of identical values, time and ID')
        # Cancellation must not wait for a blocked request or starve a different client.
        assert not start('pause', dict(base,path='/pause'), trial=False)['status']
        for _ in range(100):
            if peer.requests[-1][1].path=='/pause': break
            time.sleep(.02)
        assert peer.requests[-1][1].path=='/pause'
        started = time.monotonic()
        assert request('inspect',id='pause')['result']['data']['state']=='waiting'
        trial(poll,mappings=mappings)
        assert not request('remove',id='pause')['status'] and time.monotonic()-started<1.8
        assert not start('expires',poll,trial=False,mappings=mappings,timeoutMs=2000)['status']
        wait('expires',lambda x:x.get('data',{}).get('ok'))
        assert not request('remove',id='expires')['status']
        assert not start('expires',dict(poll,staleAfter=1),trial=False,mappings=mappings)['status']
        stale=wait('expires',lambda x:x.get('data',{}).get('channels',[{}])[0].get('quality')=='stale')
        assert all(p['value'] is None for p in stale['data']['channels'])
        print('PASS concurrent request, cancellation, reconfiguration, bad type and stale values')
        peer.online = False
        offline = dict(queued,path='/offline',targetId='same-device')
        assert not start('restart',offline,trial=False,secrets=slots)['status']
        wait('restart',lambda x:x.get('data',{}).get('spool',{}).get('messages')==1)
        old = peer.requests[-1][3]
        assert not request('stop',id='restart')['status']
        assert not start('restart',dict(offline,path='/changed'),trial=False,secrets=slots)['status']
        quarantined=wait('restart',lambda x:x.get('data',{}).get('state')=='warning')['data']
        assert quarantined['ok'] and quarantined['reports'][0]['httpStatus']==200
        assert '隔离' in quarantined['spool']['warning'] and not quarantined['spool'].get('error')
        assert not any(url.path=='/changed' and raw==old for _,url,_,raw in peer.requests)
        assert not request('stop',id='restart')['status']
        peer.online = True
        rotated = secrets.token_hex(16)
        assert not start('restart',offline,trial=False,secrets=slots,password=rotated)['status']
        wait('restart',lambda x:x.get('data',{}).get('spool',{}).get('resent')==1)
        assert any(url.path=='/offline' and raw==old and headers['Authorization']=='Bearer '+rotated
                   for _,url,headers,raw in peer.requests)
        print('PASS instance restart, changed-target isolation and replay after credential rotation')

        def hits(path):
            return [h for _,url,h,_ in peer.requests if url.path==path]

        def wait_spool(ident, **expected):
            return wait(ident,lambda r:all(r.get('data',{}).get('spool',{}).get(k)==v
                                           for k,v in expected.items()))['data']

        def stop(ident):
            assert not request('stop',id=ident)['status']

        cached = dict(base,cache=True,idempotent=True)
        key = 'Idempotency-Key'
        invalid = dict(cached,headers=[dict(key=key.lower(),value='same-for-all')])
        assert start('bad',invalid)['status']==422
        custom = dict(cached,headers=[dict(key='X-Unique',value='${messageId}')])
        trial(custom)
        assert key not in hits('/send')[-1] and len(hits('/send')[-1]['X-Unique'])==32
        preview = trial(cached,httpTest='preview')['preview']['headers']
        assert any(line.startswith(key+': ') for line in preview)
        peer.failures['/limit']=429
        assert not start('limit',dict(cached,path='/limit'),trial=False)['status']
        wait_spool('limit',messages=1)
        del peer.failures['/limit']
        wait_spool('limit',messages=0,resent=1)
        ids=[h[key] for h in hits('/limit')]
        assert len(ids)==2 and len(ids[0])==32 and ids[0]==ids[1],ids
        stop('limit')
        print('PASS stable default Idempotency-Key on 429, masked preview, custom deduplication and static key rejection')

        # A route credential must always be bound, even with a fixed targetId.
        a,b=secrets.token_hex(12),secrets.token_hex(12)
        def route_slot(value):
            return [dict(key='route',password=value)]
        route=dict(cached,path='/device/${secret.route}/upload',targetId='binding')
        pa,pb=('/device/'+v+'/upload' for v in (a,b))
        peer.failures[pa]=503
        assert not start('tenant',route,trial=False,secrets=route_slot(a))['status']
        wait_spool('tenant',messages=1)
        old_id=hits(pa)[0][key]
        stop('tenant')
        for f in (home/'spool'/'tenant').rglob('*'):
            assert a not in str(f) and (not f.is_file() or a.encode() not in f.read_bytes())
        # A new target, another failing rule and the isolated old queue coexist.
        other_rule=dict(cached,key='other',path='/other-device')
        peer.failures.update({pb:503,'/other-device':503})
        assert not start('tenant',[route,other_rule],trial=False,secrets=route_slot(b))['status']
        wait_spool('tenant',quarantined=1,messages=2,dropped=0)
        other_id=hits('/other-device')[0][key]
        del peer.failures['/other-device']
        data=wait_spool('tenant',quarantined=1,messages=1,resent=1,dropped=0)
        assert [r['pending'] for r in data['reports']]==[1,0]
        assert [h[key] for h in hits('/other-device')]==[other_id,other_id]
        assert len(hits(pb))>=2 and all(h[key]!=old_id for h in hits(pb))
        stop('tenant')
        del peer.failures[pa],peer.failures[pb]
        reordered=dict(reversed(list(dict(route,interval=30,name='renamed').items())))
        assert not start('tenant',reordered,trial=False,secrets=route_slot(a))['status']
        wait('tenant',lambda x:len(hits(pa))>=3)
        wait_spool('tenant',quarantined=1,messages=0,resent=1,dropped=0)
        assert hits(pa)[1][key]==old_id and hits(pa)[2][key]!=old_id
        stop('tenant')
        print('PASS route changes cannot cross-deliver; isolated queues do not block new writes or other rules')
        print('PASS independent backoff, FIFO replay, stable field ordering, renamed rule and interval change')

        for idx,opts in enumerate([dict(query=[dict(key='device',value='${secret.route}')]),
                                   dict(headers=[dict(key='X-Device',value='${secret.route}')]),
                                   dict(template='{"device":"${secret.route}"}'),{},{}]):
            ident='binding'+str(idx)
            path='/'+ident
            r=dict(cached,path=path,**opts)
            def binding(v):
                if idx==4:return dict(password=v)
                extra=dict(headers=[dict(key='X-Site',value='${secret.route}')]) if idx==3 else {}
                return dict(secrets=route_slot(v),**extra)
            peer.failures[path]=503
            assert not start(ident,r,trial=False,**binding(a))['status']
            wait_spool(ident,messages=1)
            stop(ident)
            del peer.failures[path]
            assert not start(ident,r,trial=False,**binding(b))['status']
            wait(ident,lambda x:x.get('data',{}).get('reports',[{}])[0].get('sent'))
            wait_spool(ident,quarantined=1,resent=0,messages=0)
            assert len(hits(path))==2 and hits(path)[0][key]!=hits(path)[1][key]
            stop(ident)
        print('PASS query, rule and common headers, JSON route and ambiguous bearer-only target isolation')

        # Force an open failure independently of root privileges.
        (home/'spool'/'refused').write_bytes(b'not a directory')
        peer.failures['/refused']=503
        assert not start('refused',dict(cached,path='/refused',interval=1),trial=False)['status']
        failed=wait_spool('refused',messages=0,dropped=1)
        assert failed['spool']['error'] and not failed['ok']
        (home/'spool'/'refused').unlink()
        (home/'spool'/'refused').mkdir()
        recovered=wait('refused',lambda x:x.get('data',{}).get('spool',{}).get('messages',0)>0,seconds=9)
        assert not recovered['data']['spool'].get('error') and recovered['data']['spool']['dropped']>=1
        del peer.failures['/refused']
        stop('refused')
        print('PASS refused writes counted and storage reopened after directory repair without restart')

        slow=dict(base,path='/slow',key='slow')
        fast=dict(cached,path='/busy',key='fast')
        assert not start('busy',[slow,fast],trial=False)['status']
        busy=wait('busy',lambda x:len(x.get('data',{}).get('reports',[]))==2 and
                  x['data']['reports'][1]['sent']==1)['data']['reports'][1]
        assert busy['queued']==1 and busy['cached']==busy['failed']==0 and len(hits('/busy'))==1
        wait_spool('busy',resent=0,messages=0)
        stop('busy')
        print('PASS healthy rule queued behind slow request is counted separately from failed deliveries')

        peer.failures['/missing']=404
        missing=dict(cached,path='/missing',interval=1)
        healthy=dict(base,key='ok',path='/healthy',interval=1)
        assert not start('backoff',[missing,healthy],trial=False)['status']
        status=wait('backoff',lambda x:len(hits('/healthy'))>=3)['data']
        bad=status['reports'][0]
        assert len(hits('/missing'))==1 and bad['nextMs']-bad['lastMs']>=59000 and '地址' in bad['error']
        assert status['spool']['messages']==0
        del peer.failures['/missing']
        trial(missing)
        assert len(hits('/missing'))==2
        stop('backoff')
        assert not start('backoff',missing,trial=False)['status']
        wait('backoff',lambda x:x.get('data',{}).get('ok'))
        assert len(hits('/missing'))==3
        stop('backoff')
        print('PASS 404 cool-down leaves other rules and manual trials available; restart resumes immediately')

        # Partial success is not an endpoint rejection. Healthy samples must
        # still be refreshed sooner than their normal three-period TTL.
        short_poll=dict(poll,path='/partial',interval=1,checks=[],timePath='')
        assert not start('partial',short_poll,trial=False,mappings=mappings)['status']
        partial=wait('partial',lambda x:x.get('data',{}).get('reports',[{}])[0].get('failed')==1)['data']
        assert [p['quality'] for p in partial['channels']]==['good','bad']
        full=wait('partial',lambda x:x.get('data',{}).get('ok'),seconds=3)['data']
        assert [p['value'] for p in full['channels']]==[12.6,True]
        stop('partial')
        print('PASS a single missing field does not pause healthy points for 60 seconds')

        # Hold the first live request across two sampling deadlines.
        ordered=dict(cached,path='/late',interval=1,template='{"id":"${messageId}","t":${timestamp}}')
        assert not start('late',ordered,trial=False)['status']
        done=wait('late',lambda x:x.get('data',{}).get('reports',[{}])[0].get('sent',0)>=4,seconds=13)['data']
        stop('late')
        sent=[json.loads(item[3]) for item in peer.requests if item[1].path=='/late']
        assert sent[0]==sent[1] and len({x['id'] for x in sent[1:]})==len(sent)-1
        assert all(a['t']<b['t'] for a,b in zip(sent[1:],sent[2:])),sent
        assert done['spool']['resent']==1 and not done['spool']['dropped']
        print('PASS delayed 503 preserves original FIFO order and counts only one retry')

        first=dict(base,key='slow',path='/medium',interval=1)
        second=dict(cached,key='fast',path='/immediate',interval=2)
        assert not start('fair',[first,second],trial=False)['status']
        fair=wait('fair',lambda x:len(hits('/immediate'))>=4,seconds=10)['data']
        assert len(hits('/medium'))>=4 and fair['spool']['messages']<=1
        assert not fair['spool']['resent'] and not any(r['failed'] for r in fair['reports'])
        stop('fair')
        print('PASS repeated slow and fast rules share turns without building a continuous backlog')

        def resolve(ident,issue,decision,confirmed=True,version=None):
            if version is None:
                version=request('inspect',id=ident)['result']['data']['reports'][0].get('issueVersion','')
            return request('http.resolve',id=ident,rule='report',messageId=issue,
                           issueVersion=version,decision=decision,confirmed=confirmed)['status']

        # Values can make a valid template overflow only for a specific sample.
        wide_map=[dict(key='p',rule='read',path='p',type='float64')]
        assert not start('wide',dict(short_poll,path='/wide'),trial=False,mappings=wide_map)['status']
        wait('wide',lambda x:x.get('data',{}).get('ok'))
        wide=dict(cached,path='/expanded',interval=1,instanceId='wide',points=['p'],
                  template='['+','.join(['${p}']*450)+']')
        assert not start('expanded',[slow,wide],trial=False)['status']
        isolated=wait('expanded',lambda x:x.get('data',{}).get('spool',{}).get('quarantined')==1)['data']
        issue_id=isolated['reports'][1]['issueId']
        assert isolated['reports'][1]['issueStatus']==0 and not isolated['spool']['dropped']
        wait('expanded',lambda x:len(hits('/expanded'))>=1)
        stop('expanded')
        assert not start('expanded',wide,trial=False)['status']
        x=wait('expanded',lambda x:x.get('data',{}).get('state')=='warning')['data']
        assert x['ok'] and x['reports'][0]['issueId']==issue_id and not x['spool']['messages']
        assert resolve('expanded',issue_id,'retry')==422
        assert resolve('expanded',issue_id,'discard',False)==400
        assert resolve('expanded',issue_id,'discard')==0
        wait_spool('expanded',quarantined=0,dropped=1)
        assert resolve('expanded',issue_id,'discard')==409
        stop('expanded');stop('wide')
        print('PASS oversized sample isolated, healthy samples sent, invalid retry retained, confirmed discard only')

        # Reject a replay. Neither a restart nor a different route may
        # silently resubmit the rejected sample.
        rejected=dict(cached,path='/rejected')
        peer.failures['/rejected']=503
        assert not start('rejected',rejected,trial=False)['status']
        wait_spool('rejected',messages=1)
        original=hits('/rejected')[0][key]
        peer.failures['/rejected']=404
        isolated=wait_spool('rejected',quarantined=1,messages=0,dropped=0)
        assert isolated['reports'][0]['issueId']==original and isolated['reports'][0]['issueStatus']==404
        stop('rejected')
        del peer.failures['/rejected']
        assert not start('rejected',dict(rejected,path='/elsewhere'),trial=False)['status']
        # Stopping mid-request deliberately saves that request as unconfirmed.
        # Finish it first so only the rejected record can remain on disk.
        wait('rejected',lambda x:x.get('data',{}).get('state')=='warning')
        wait_spool('rejected',quarantined=1,messages=0)
        assert resolve('rejected',original,'retry')==409
        stop('rejected')
        assert not start('rejected',rejected,trial=False)['status']
        recovered=wait('rejected',lambda x:x.get('data',{}).get('state')=='warning')['data']
        assert recovered['reports'][0]['issueId']==original and hits('/rejected')[-1][key]!=original
        assert resolve('rejected','a'*32,'retry')==409
        assert resolve('rejected',original,'retry')==0
        wait_spool('rejected',messages=0,quarantined=0,resent=1,dropped=0)
        assert len(hits('/rejected'))==4 and hits('/rejected')[-1][key]==original
        stop('rejected')
        print('PASS 503 then 404 retained across restart, explicit retry uses same target and message ID')

        # A confirmed retry can arrive while a newer live sample is on the
        # wire. That live acknowledgement must never retire the retry.
        concurrent=dict(cached,path='/inflight')
        peer.failures['/inflight']=503
        assert not start('simultaneous',concurrent,trial=False)['status']
        wait_spool('simultaneous',messages=1)
        peer.failures['/inflight']=404
        row=wait_spool('simultaneous',quarantined=1)['reports'][0]
        stop('simultaneous')
        del peer.failures['/inflight']
        peer.release=threading.Event()
        assert not start('simultaneous',dict(concurrent,interval=1),trial=False)['status']
        try:
            wait('simultaneous',lambda x:len(hits('/inflight'))==3)
            assert resolve('simultaneous',row['issueId'],'retry')==0
            wait_spool('simultaneous',messages=3,quarantined=0,dropped=0)
        finally:
            peer.release.set()
        wait_spool('simultaneous',messages=0,resent=1,dropped=0)
        ids=[h[key] for h in hits('/inflight')]
        assert ids[3]==ids[0]==ids[1] and ids.count(ids[2])==1 and len(set(ids))==len(ids)-2
        stop('simultaneous')
        print('PASS retry while a live request is in flight preserves both identities and acknowledgements')

        def populate(ident, path, **extra):
            rule=dict(cached,path=path,**extra)
            peer.failures[path]=503
            assert not start(ident,rule,trial=False)['status']
            wait_spool(ident,messages=1)
            return rule,hits(path)[0][key]

        # Leave 132 bytes for the next 122-byte sample. A 161-byte
        # rejection cannot fit and its source segment is still in use.
        full,first_id=populate('full-active','/full-active',interval=1)
        stop('full-active')
        active=next((home/'spool'/'full-active').glob('h2-*'))
        seed=next(active.glob('*.seg')).read_bytes()
        assert len(seed)==122 and seed[88:120].decode()==first_id
        count=(8<<20)//len(seed)-1
        per_segment=(1<<20)//len(seed)
        stamp=struct.unpack_from('<Q',seed,8)[0]-count
        for begin in range(0,count,per_segment):
            block=bytearray()
            for i in range(begin,min(count,begin+per_segment)):
                body=bytearray(seed[8:])
                struct.pack_into('<Q',body,0,stamp+i)
                if i:
                    body[8]=1
                    body[80:112]=('%032x'%i).encode()
                block.extend(struct.pack('<II',len(body),zlib.crc32(body))+body)
            (active/('%016x.seg'%begin)).write_bytes(block)
        peer.failures['/full-active']=422
        assert not start('full-active',full,trial=False,spoolMb=8)['status']
        d=wait_spool('full-active',quarantined=1,dropped=0)
        assert d['reports'][0]['issueId']==first_id and not d['spool'].get('error')
        assert d['spool']['messages'] in (count-1,count)
        stop('full-active')
        del peer.failures['/full-active']
        assert not start('full-active',full,trial=False,spoolMb=8)['status']
        d=wait('full-active',lambda x:x.get('data',{}).get('reports',[{}])[0].get('sent',0)>=3)['data']
        assert d['spool']['quarantined']==1 and not d['spool']['dropped'] and not d['spool'].get('error')
        assert [h[key] for h in hits('/full-active')][:5]==[first_id,first_id]+['%032x'%i for i in range(1,4)]
        assert resolve('full-active',first_id,'retry')==0
        wait_spool('full-active',quarantined=0,dropped=0)
        stop('full-active')
        # The confirmed prefix of the first segment still exists. Only
        # one new copy belongs at the back, after all queued samples.
        assert max(active.glob('*.seg')).read_bytes().count(first_id.encode())==1
        assert [h[key] for h in hits('/full-active')].count(first_id)==2
        print('PASS 8 MiB FIFO isolates a 422, restarts at the same capacity and delivers the next IDs in order')

        # The source can be unavailable with an existing older FIFO.
        restore,previous=populate('recovery','/recovery',interval=4)
        stop('recovery')
        path=home/'spool'/'recovery'
        path.rename(home/'unmounted')
        path.write_text('not mounted')
        del peer.failures['/recovery']
        assert not start('recovery',restore,trial=False)['status']
        wait('recovery',lambda r:r.get('data',{}).get('spool',{}).get('error'))
        time.sleep(.25)
        assert len(hits('/recovery'))==1
        path.unlink();(home/'unmounted').rename(path)
        wait('recovery',lambda r:r.get('data',{}).get('reports',[{}])[0].get('sent',0)>=2,seconds=9)
        ids=[h[key] for h in hits('/recovery')]
        assert ids[:2]==[previous,previous] and len(set(ids[1:]))==len(ids)-1
        stop('recovery')
        print('PASS late storage recovery drains the old head before sending any newer request')

        # A failed exception write is a pending local move, never permission
        # to submit the rejected ID to the server a third time.
        blocked,old_id=populate('badstore','/badstore')
        part=next((home/'spool'/'badstore').glob('h2-*'))
        conflict=part.with_name('e'+part.name[1:])
        conflict.write_text('cannot create exception queue')
        peer.failures['/badstore']=404
        wait('badstore',lambda r:r['data']['reports'][0]['httpStatus']==404 and r['data']['spool'].get('error'))
        stop('badstore');conflict.unlink()
        del peer.failures['/badstore']
        assert not start('badstore',blocked,trial=False)['status']
        d=wait('badstore',lambda r:r.get('data',{}).get('ok'))['data']
        assert d['reports'][0]['issueId']==old_id and d['spool']['quarantined']==1
        assert [h[key] for h in hits('/badstore')].count(old_id)==2
        stop('badstore')
        print('PASS exception partition write failure survives restart without automatic network retry')

        # A healthy active queue must not hide a failed exception partition,
        # nor should the error survive repair until the next network outage.
        wide2=dict(wide,path='/widepost',instanceId='wide2',interval=2)
        assert not start('disk',wide2,trial=False)['status']
        wait('disk',lambda r:r.get('data',{}).get('reports',[{}])[0].get('result')=='skipped')
        stop('disk')
        part=next((home/'spool'/'disk').glob('h2-*'))
        conflict=part.with_name('e'+part.name[1:])
        conflict.write_text('not writable')
        assert not start('wide2',dict(short_poll,path='/wide2'),trial=False,mappings=wide_map)['status']
        wait('wide2',lambda r:r.get('data',{}).get('ok'))
        assert not start('disk',wide2,trial=False)['status']
        wait_spool('disk',dropped=1)
        conflict.unlink();conflict.mkdir()
        d=wait('disk',lambda r:r.get('data',{}).get('ok') and r['data']['reports'][0]['sent']>=2,seconds=9)['data']
        assert not d['spool'].get('error') and d['spool']['dropped']==1
        stop('disk');stop('wide2')
        print('PASS repaired exception directory clears the disk alarm without another network failure')

        # The old confirmation must expire even if a later rejection has
        # the same message ID. Preserve a non-sensitive reason across restart.
        business,mid=populate('business','/business',checks=checks)
        del peer.failures['/business']
        rejected=wait_spool('business',quarantined=1)['reports'][0]
        version=rejected['issueVersion']
        stop('business')
        assert not start('business',business,trial=False)['status']
        row=wait('business',lambda r:r.get('data',{}).get('ok'))['data']['reports'][0]
        assert row['issueVersion']==version and row['issueId']==mid and row['issueStatus']==200
        assert row['issueReason']=='业务回执不符合预期' and row['error']==''
        print('PASS HTTP 200 business rejection retains its category and version across restart')
        peer.failures['/business']=422
        assert resolve('business',mid,'retry',version=version)==0
        row=wait_spool('business',quarantined=1)['reports'][0]
        assert row['issueVersion']!=version and row['issueId']==mid and row['issueStatus']==422
        for decision in ('discard','retry'):
            assert resolve('business',mid,decision,version=version)==409
        assert resolve('business',mid,'discard',version='')==409
        assert resolve('business',mid,'discard',version=row['issueVersion'])==0
        stop('business')
        print('PASS stale confirmation cannot discard or retry a later rejection of the same ID')

        limited,mid=populate('resolve-limit','/resolve-limit')
        peer.failures['/resolve-limit']=404
        wait_spool('resolve-limit',quarantined=1)
        stop('resolve-limit')
        peer.failures['/resolve-limit']=429
        assert not start('resolve-limit',limited,trial=False)['status']
        d=wait('resolve-limit',lambda r:r.get('data',{}).get('reports',[{}])[0].get('httpStatus')==429)['data']
        assert resolve('resolve-limit',mid,'retry')==0
        del peer.failures['/resolve-limit']
        time.sleep(1)
        after=wait_spool('resolve-limit',messages=2,quarantined=0,resent=0)['reports'][0]
        assert len(hits('/resolve-limit'))==3 and after['nextMs']-d['reports'][0]['lastMs']>=119000
        stop('resolve-limit')
        print('PASS manual retry respects the outstanding HTTP 429 Retry-After deadline')

        # Exercise the actual crash window on a multi-record segment. Only
        # terminate the isolated subprocess created by this test.
        crash,mid=populate('crash','/crash',interval=1)
        wait('crash',lambda r:r['data']['spool']['messages']>=2)
        stop('crash')
        peer.failures['/crash']=404
        crash['interval']=60
        assert not start('crash',crash,trial=False)['status']
        original=wait_spool('crash',quarantined=1)['reports'][0]
        proc.kill();proc.wait(timeout=5);proc.stdin.close();proc.stdout.close()
        proc=subprocess.Popen([str(fixture)],text=True,stdin=subprocess.PIPE,stdout=subprocess.PIPE,
                              env=dict(os.environ,GW_PLUGIN_HOME=str(home)))
        del peer.failures['/crash']
        assert not start('crash',crash,trial=False)['status']
        d=wait('crash',lambda r:r.get('data',{}).get('ok') and not r['data']['spool']['messages'])['data']
        assert d['reports'][0]['issueId']==mid and d['reports'][0]['issueVersion']==original['issueVersion']
        assert [h[key] for h in hits('/crash')].count(mid)==2
        stop('crash')
        print('PASS abrupt process restart cannot both deliver and offer a rejected ID for manual retry')
    finally:
        proc.stdin.close()
        assert proc.wait(timeout=8)==0
        peer.shutdown()
        peer.server_close()


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--fixture',type=pathlib.Path,default=ROOT/'tests/plugin_runtime_fixture')
    parser.add_argument('--address')
    args = parser.parse_args()
    candidates = subprocess.check_output(['hostname','-I'],text=True).split()
    address = args.address or next((s for s in candidates if ':' not in s and ipaddress.ip_address(s).is_private),None)
    if not address:
        raise SystemExit('Use an isolated test network and specify --address with its private IP')
    with tempfile.TemporaryDirectory() as tmp:
        run(args.fixture.resolve(),pathlib.Path(tmp),address)
