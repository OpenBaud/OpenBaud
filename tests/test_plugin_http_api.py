#!/usr/bin/env python3
"""HTTP Client through the web API, including task drafts and retained credentials."""
import http.server
import ipaddress
import json
import secrets
import ssl
import subprocess
import tempfile
import threading
import urllib.request
from pathlib import Path
from test_plugin_http_client import Peer, create_ca, issue


def check_http(api, home):
    addr = next(s for s in subprocess.check_output(['hostname','-I'],text=True).split()
                if ':' not in s and ipaddress.ip_address(s).is_private)
    ca, key = create_ca(home, 'TestPlatform')
    leaf, private = issue(home, 'cloud', ca, key, san='IP:'+addr)
    token, slot = secrets.token_hex(16), secrets.token_hex(12)
    with http.server.ThreadingHTTPServer((addr, 0), Peer) as peer:
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(leaf, private)
        peer.socket = ctx.wrap_socket(peer.socket, server_side=True)
        peer.requests = []
        threading.Thread(target=peer.serve_forever, daemon=True).start()
        try:
            poll = dict(key='read',mode='poll',method='GET',name='Read',path='/read',interval=60,
                        headers=[dict(key='X-Client-Key',value='${secret.tenant}')])
            points = [dict(key='power',path='data[0].k',type='float64',rule='read',name='Power',scale=.001)]
            cfg = dict(baseUrl='https://%s:%d'%peer.server_address,allowPrivate=True,
                       caCertificate=ca.read_text(),auth='bearer',secrets=[dict(key='tenant')])
            draft = api.create('http-client',dict(operations=[poll],points=points),cfg)
            config = dict(cfg,reports=[poll],mappings=points,password=token,secrets=[dict(key='tenant',password=slot)])
            document = dict(key='upload',method='POST',path='/${secret.tenant}/${deviceId}',points=['power'],
                            template='{"v":${power},"time":${timestamp}}')
            api.action('native.validate',definition=dict(draft,operations=[document],points=[]))
            for invalid in ('{"v":1,}', '{"x":1,"x":2}', '{"value":${missing}}'):
                api.action('native.validate',400,definition=dict(draft,operations=[dict(document,template=invalid)],points=[]))
            saved = api.save(draft,config)
            masked = saved['config']
            assert masked['passwordSet'] and masked['secrets'][0]['passwordSet']
            assert not any(t in json.dumps(api.action('list')) for t in (token,slot))
            options = dict(instanceId=saved['id'],httpRule='read')
            api.action('native.trial',400,definition=draft,config=masked,**options,httpTest='send')
            api.action('native.trial',400,definition=draft,config=dict(masked,baseUrl='https://different.invalid'),
                       **options,httpTest='preview')
            for change in (dict(caCertificate=''),dict(allowPrivate=False)):
                api.action('native.trial',400,definition=draft,config=dict(masked,**change),
                           **options,httpTest='preview')
            api.trial(draft,masked,**options,httpTest='connect')
            preview = api.trial(draft,masked,**options,httpTest='preview')['preview']
            assert all(t not in json.dumps(preview) for t in (token,slot)) and not peer.requests,preview
            api.trial(draft,masked,12.6,**options,httpTest='send',confirmed=True)
            assert len(peer.requests)==1
            assert peer.requests[0][2]['Authorization']=='Bearer '+token and peer.requests[0][2]['X-Client-Key']==slot
            # Re-saving the form with blank password inputs must keep credentials scoped to this origin.
            api.action('instance.save',id=saved['id'],revision=saved['revision'],plugin=draft['id'],
                       name='HTTP client',config=dict(masked,password=''),enabled=False,history=True)
            def mcp(args):
                req = urllib.request.Request('http://127.0.0.1:%d/api/plugins/mcp'%api.port,
                    data=json.dumps(dict(jsonrpc='2.0',id=1,method='tools/call',
                                         params=dict(name='gateway_plugins',arguments=args))).encode(),
                    headers={'Content-Type':'application/json','X-GW-Setup':'1','X-GW-Token':'isolated-creation-test'})
                with urllib.request.urlopen(req,timeout=5) as r:
                    assert json.load(r)['result']['isError']
            mcp(dict(action='instance.start',id=saved['id']))
            mcp(dict(action='http.resolve',id=saved['id'],rule='read',messageId='a'*32,decision='discard',confirmed=True))
            api.action('http.resolve',400,id=saved['id'],rule='read',messageId='a'*32,decision='retry')
            mcp(dict(action='native.trial',definition=draft,config=masked,**options,httpTest='send',confirmed=True))
            api.action('instance.start',id=saved['id'])
            api.wait(saved,lambda d:d.get('ok') and d['channels'][0]['value']==12.6)
            api.action('http.resolve',409,id=saved['id'],rule='read',messageId='a'*32,decision='retry',confirmed=True)
            assert len(peer.requests)==2 and peer.requests[-1][2]['X-Client-Key']==slot
            api.action('instance.stop',id=saved['id'])
            api.passed('http-client',https=True,masked=True,poll=12.6,requests=len(peer.requests))
        finally:
            peer.shutdown()
    with http.server.ThreadingHTTPServer((addr, 0), Peer) as peer:
        peer.requests = []
        threading.Thread(target=peer.serve_forever, daemon=True).start()
        try:
            cfg = dict(baseUrl='http://%s:%d'%peer.server_address,allowPrivate=True,
                       reports=[dict(key='push',method='PATCH',path='/push',template='{"ok":true}')],mappings=[])
            api.action('native.trial',400,definition=draft,config=dict(cfg,auth='bearer',password=token),
                       httpTest='send',httpRule='push',confirmed=True)
            api.trial(draft,cfg,httpRule='push',httpTest='send',confirmed=True)
            assert len(peer.requests)==1 and peer.requests[0][0]=='PATCH' and json.loads(peer.requests[0][3])=={'ok':True}
            print('PASS HTTP JSON PATCH and cleartext credential rejection',flush=True)
        finally:
            peer.shutdown()


def check_history(home):
    from test_history_api import Gateway, wait, ROOT
    addr = next(s for s in subprocess.check_output(['hostname','-I'],text=True).split()
                if ':' not in s and ipaddress.ip_address(s).is_private)
    (home/'history').mkdir()
    gw = Gateway(home,home/'history')
    with http.server.ThreadingHTTPServer((addr,0),Peer) as peer:
        peer.requests = []
        threading.Thread(target=peer.serve_forever,daemon=True).start()
        gw.start(ROOT/'tests/httpd_fixture')
        try:
            definition = dict(protocol='http-client',id='test-http-manual',name='HTTP',version='1.0.0')
            pkg = gw.action('native.save',definition=definition,taskId='')
            cfg = dict(baseUrl='http://%s:%d'%peer.server_address,allowPrivate=True,
                       reports=[dict(key='poll',mode='poll',method='GET',path='/read',interval=60)],
                       mappings=[dict(key='power',rule='poll',type='float64',path='data[0].k',scale=.001,unit='kW'),
                                 dict(key='running',rule='poll',type='bool',path='data[0].b')])
            job = gw.action('native.trial',definition=definition,config=cfg,httpRule='poll',httpTest='send',confirmed=True)
            def complete():
                item = gw.action('native.trial.get',id=job['id'])
                return item if item['phase']!='running' else None
            assert wait('trial',complete)['phase']=='trial_success'
            gw.action('native.trial.stop',id=job['id'])
            assert not gw.get('/api/history/datasets')['items']
            device = gw.action('instance.save',plugin=pkg['id'],name='Power',config=cfg,enabled=True,history=True)
            def current():
                rows = gw.action('variables',instanceId=device['id'])['points']
                return rows if len(rows)==2 and all(p.get('hasValue') for p in rows) else None
            points = wait('read-only HTTP sources',current)
            assert not any(p['writable'] for p in points) and points[0]['value']==12.6
            def series():
                datasets = gw.get('/api/history/datasets')['items']
                if not datasets or datasets[0]['seriesCount']!=2:
                    return None
                assert len(datasets)==1
                items = gw.get('/api/history/datasets/%s/series'%datasets[0]['id'])['items']
                return {p['key']:p for p in items}
            items = wait('HTTP history',series)
            assert items['power']['unit']=='kW'
            # Series registration precedes asynchronous sample publication.
            def observed():
                latest = gw.post('/api/history/latest',dict(seriesIds=[items['power']['id']]))['items']
                return latest[0].get('lastObserved') if latest else None
            latest = wait('HTTP history value',observed)
            assert latest['value']==12.6 and latest['quality']=='good' and len(peer.requests)==2
            print('PASS manual installation, read-only points, history and trial isolation',flush=True)
        finally:
            gw.stop()
            peer.shutdown()


if __name__=='__main__':
    from test_plugin_creation import Api, ROOT
    from test_plugin_lifecycle import create_registry_cli
    import os
    with tempfile.TemporaryDirectory() as directory:
        home = Path(directory)
        os.environ['GW_CODEX_BIN'] = create_registry_cli(home)
        api = Api(ROOT, home, {})
        try:
            check_http(api, home)
        finally:
            api.close()
    with tempfile.TemporaryDirectory() as directory:
        check_history(Path(directory))
