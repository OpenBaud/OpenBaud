"""Delete real plugin conversations with an isolated peer and loopback meter."""
import hashlib
import http.client
import json
import os
from pathlib import Path
import signal
import shutil
import socket
import sqlite3
import subprocess
import tempfile
import time
from test_plugin_creation import Meter
from test_plugin_lifecycle import create_registry_cli

ROOT = Path(__file__).resolve().parents[1]


def check_package_edits(action, thread, home):
    definition=dict(id='attached-meter',protocol='modbus-tcp',name='Meter',version='1.0.0',
                    points=[dict(key='temp',name='Temp',function=3,address=0,type='float32',byteOrder='ABCD')])
    creation=action('task.create',conversationOnly=True,requestId='partial-meter',protocol='modbus-tcp',goal='Create a meter')
    thread(creation)
    partial={'channels':{'device':{'transport':'tcp'}}}
    for invalid in ([], {'channels':{'device':1}}, {'nested':{'password':'fixture'}}, {'comment':'x'*9000}):
        action('native.prepare',taskId=creation['id'],definition=definition,config=invalid,expected=400)
    prepared=action('native.prepare',taskId=creation['id'],definition=definition,config=partial)
    assert prepared['phase']=='installed' and prepared['nativeConfig']==partial
    assert not any(i['plugin']==definition['id'] for i in action('list')['instances'])
    action('instance.save',plugin=definition['id'],name='Incomplete',config=partial,expected=400)
    base=action('plugin.get',id=definition['id'])
    source=home/'plugins/incoming/vendor-meter'
    shutil.copytree(base['directory'],source)
    skill=Path('skills/meter/SKILL.md')
    (source/skill.parent).mkdir(parents=True)
    (source/skill).write_text('Meter reference')
    (source/'README.md').write_text('Vendor manual')
    codex_file=source/'.codex-plugin/plugin.json'
    codex=json.loads(codex_file.read_text())
    codex.update(skills='./skills',description='Vendor documentation',author={'name':'Fixture'})
    codex_file.write_text(json.dumps(codex))
    manifest=source/'gateway-plugin.json'
    vendor=json.loads(manifest.read_text());vendor['vendorModel']='M100';manifest.write_text(json.dumps(vendor))
    action('install',directory=str(source),baseHash=base['baseHash'])
    pkg=action('plugin.get',id=definition['id'])
    edit=dict(pkg['definition'],version='1.0.1',name='Updated meter')
    edit['points'][0]['address']=4
    action('native.save',definition=edit,baseHash=pkg['baseHash'])
    saved=action('plugin.get',id=definition['id']);snapshot=Path(saved['directory'])
    assert (snapshot/skill).read_bytes()==(source/skill).read_bytes()
    assert (snapshot/'README.md').read_bytes()==(source/'README.md').read_bytes()
    assert json.loads((snapshot/'.codex-plugin/plugin.json').read_text())==dict(codex,version='1.0.1')
    assert saved['definition']['vendorModel']=='M100'
    versions=set(snapshot.parent.iterdir())
    action('native.save',definition=edit,baseHash=pkg['baseHash'])
    for fields in ({},{'baseHash':pkg['baseHash']}):
        action('native.save',definition=definition,expected=409,**fields)
        action('install',directory=str(source),expected=409,**fields)
    assert set(snapshot.parent.iterdir())==versions
    assert action('plugin.get',id=definition['id'])['baseHash']==saved['baseHash']
    registry=home/'registry.json'
    rows=json.loads(registry.read_text());rows[definition['id']]['enabled']=False;registry.write_text(json.dumps(rows))
    action('refresh')
    edit.update(version='1.0.2',name='Disabled meter')
    action('native.save',definition=edit,baseHash=saved['baseHash'])
    for method in ('refresh','rollback','refresh'):
        action(method,id=definition['id'])
        assert not next(p for p in action('list')['plugins'] if p['id']==definition['id'])['enabled']
        assert not json.loads(registry.read_text())[definition['id']]['enabled']
    action('uninstall',id=definition['id'])
    for fields in ({},{'baseHash':saved['baseHash']}):
        action('native.save',definition=definition,expected=409,**fields)
    print('PASS incomplete optional configuration, package metadata, stale edits, disabled updates and rollback',flush=True)


def check_migration(action, thread, request, delete, stop, start, home):
    root=home/'plugins';state_file=root/'state.json'
    pending=action('task.create',conversationOnly=True,requestId='old-prepared',protocol='modbus-tcp',goal='Create legacy meter')
    tid=thread(pending)
    old=action('task.create',requestId='pre-index',protocol='custom',goal='Previous request')
    owner=request('/api/threads',{})['thread']['id']
    unfinished=action('task.create',conversationOnly=True,requestId='old-working',protocol='custom',goal='Create a custom reader')
    unfinished_thread=thread(unfinished)
    blocked=action('task.create',requestId='bad-material',protocol='custom',goal='Archive old input')
    unavailable=Path(blocked['workspace'])/'materials'/('c'*32)
    unavailable.mkdir(parents=True)
    blocked['references']=[dict(name='legacy.txt',path=str(unavailable),mime='text/plain')]
    old.update(threadId=owner,deleted=True,references=[dict(name='missing.pdf',path=str(Path(old['workspace'])/'materials'/('b'*32)))])
    source=Path(old['workspace'])/'source.c';source.write_text('user source')
    build=source.parent/'build';build.mkdir();(build/'obj').write_bytes(b'temporary build')
    ref=action('plugin.get',id=next(p['id'] for p in action('list')['plugins'] if p.get('protocol')=='modbus-tcp' and p['installed']))
    stop()
    side=root/'conversation-cards/plugin-setup'/(hashlib.sha256(tid.encode()).hexdigest()+'.json')
    context=json.loads(side.read_text());setup=context['setups'][0];setup.pop('createOnly')
    setup.update(phase='review',nativeDraft=dict(ref['definition'],id='old-prepared'),questions=[])
    side.write_text(json.dumps(context))
    working=side.parent/(hashlib.sha256(unfinished_thread.encode()).hexdigest()+'.json')
    doc=json.loads(working.read_text());doc['setups'][0].pop('createOnly');working.write_text(json.dumps(doc))
    recovered=root/'workspaces'/('a'*32);recovered.mkdir();(recovered/'notes.md').write_text('retained with the owning chat')
    with sqlite3.connect(str(home/'.codex/state_fixture.sqlite')) as db:
        db.execute('create table threads(id text,cwd text)');db.execute('insert into threads values (?,?)',(owner,str(recovered)))
    unused=root/'versions/unpublished'/('d'*64);unused.mkdir(parents=True);(unused/'gateway-plugin.json').write_text('{}')
    state=json.loads(state_file.read_text());state['schema']=2;state.setdefault('retiredTasks',[]).append(old);state['tasks'].append(blocked);state_file.write_text(json.dumps(state))
    start();pending_status=action('list')
    assert pending_status['migrationPending'] and pending_status['remainingLegacyTasks']>0 and pending_status['tasks']==[]
    stop();unavailable.rmdir();start();catalog=action('list')
    assert not catalog['migrationPending'] and catalog['remainingLegacyTasks']==0 and catalog['tasks']==[]
    assert action('task.get',id=pending['id'])['phase']=='installed' and action('plugin.get',id='old-prepared')
    assert not unused.parent.exists()
    assert action('task.get',id=unfinished['id'])['createOnly']
    assert source.is_file() and (recovered/'notes.md').is_file() and not any(i['plugin']=='old-prepared' for i in catalog['instances'])
    assert 'Previous request' not in state_file.read_text()
    assert 'pluginTask' not in request('/api/threads/'+owner+'/items')
    delete(owner)
    assert not source.parent.exists() and not recovered.exists()
    action('uninstall',id='old-prepared');stop()
    # Model a power loss after snapshot publication and before state commit.
    interrupted=root/'versions/old-prepared'/('f'*64);interrupted.mkdir()
    start();assert not interrupted.exists()
    action('plugin.get',id='old-prepared',expected=404)
    print('PASS old prepared conversations install once, missing materials migrate, source ownership follows chat deletion',flush=True)


def check_install_limit(action,home):
    definition=dict(protocol='modbus-tcp',name='Capacity',version='1.0.0',
                    points=[dict(key='t',name='Temp',function=3,address=0,type='int16',byteOrder='AB')])
    available=32-sum(p['installed'] for p in action('list')['plugins'])
    for i in range(available):
        action('native.save',definition=dict(definition,id='capacity-meter-'+str(i)))
    extra=dict(definition,id='another-meter')
    action('native.save',definition=extra,expected=429)
    assert not (home/'plugins/versions'/extra['id']).exists()
    action('rollback',id='attached-meter',expected=429)
    action('uninstall',id='capacity-meter-0')
    action('native.save',definition=extra)
    rows=action('list')['plugins']
    assert sum(p['installed'] for p in rows)==32 and len(rows)>32
    print('PASS the installed-package limit frees a slot on uninstall and rejects excess packages before publishing',flush=True)


def main():
    with tempfile.TemporaryDirectory(prefix='plugin-conversations-', dir=ROOT / '.build') as name:
        home = Path(name)
        (home / '.codex').mkdir()
        (home / '.codex/config.toml').write_text('approval_policy = "never"\nsandbox_mode = "read-only"\n')
        peer = ROOT / 'tests/fake_codex.py'
        peer.chmod(0o755)
        with socket.socket() as sock:
            sock.bind(('127.0.0.1', 0))
            port = sock.getsockname()[1]
        env = dict(os.environ, HOME=name, CODEX_HOME=str(home / '.codex'),
                   GW_PLUGIN_USER_HOME=name, GW_PLUGIN_HOME=str(home / 'plugins'),
                   GW_UPLOAD_DIR=str(home / 'uploads'), GW_PLUGIN_SDK=str(ROOT / 'sdk'),
                   GW_PERMISSIONS_PATH=str(home / 'permissions.json'),
                   GW_PLUGIN_URL='http://127.0.0.1:%d/api/plugins' % port,
                   GW_CODEX_BIN=create_registry_cli(home), GW_TOKEN='conversation-fixture', FAKE_MODE='plugin_context', FAKE_PLUGIN_START_DELAY='.65', FAKE_STATE=str(home / 'peer'))
        log = (home / 'gateway.log').open('w+')
        process = None
        meter = Meter(values=(25.5,18.25))

        def request(path, body=None, expected=200):
            conn = http.client.HTTPConnection('127.0.0.1', port, timeout=15)
            try:
                raw = body if isinstance(body, bytes) else json.dumps(body).encode() if body is not None else None
                conn.request('POST' if body is not None else 'GET', path, raw,
                             {'X-GW-Token':'conversation-fixture', 'X-GW-Setup':'1', 'Content-Type':'application/json'})
                response = conn.getresponse()
                data = json.loads(response.read())
                assert response.status == expected, (path, response.status, data)
                return data
            finally:
                conn.close()

        def action(action, expected=200, **fields):
            return request('/api/plugins', dict(action=action, **fields), expected)

        def start():
            nonlocal process
            process = subprocess.Popen([str(ROOT / 'tests/event_fixture'), str(port), str(peer), name],
                                       env=env, stdout=log, stderr=log)
            deadline = time.monotonic() + 15
            while True:
                try:
                    if request('/api/status')['conn']['state'] == 'ready':
                        return
                except (OSError, http.client.HTTPException):
                    pass
                assert process.poll() is None and time.monotonic() < deadline
                time.sleep(.025)

        def stop():
            if process is not None and process.poll() is None:
                process.send_signal(signal.SIGTERM)
                process.wait(timeout=15)
                assert process.returncode == 0

        def thread(task):
            tid = request('/api/threads', {'pluginTaskId':task['id']})['thread']['id']
            if not task.get('conversationOnly'):
                action('task.update', id=task['id'], threadId=tid, bindThread=True)
            assert action('task.get',id=task['id'])['threadId']==tid
            return tid

        def delete(tid):
            return request('/api/threads/' + tid + '/delete', {'confirm':True})

        def opening_request(setup):
            conn=http.client.HTTPConnection('127.0.0.1',port,timeout=8)
            conn.request('POST','/api/threads',json.dumps({'pluginTaskId':setup['id'],'reuseBound':True}),
                         {'X-GW-Token':'conversation-fixture','X-GW-Setup':'1','Content-Type':'application/json'})
            return conn

        def upload(name,payload):
            file=request('/api/uploads',{'name':name,'size':len(payload),'mime':'text/plain'})['id']
            request('/api/uploads/'+file+'/0',payload)
            request('/api/uploads/'+file+'/complete',{})
            return file

        def start_count(setup):
            frames=(home/'peer.rpc.jsonl').read_text().splitlines()
            return sum(1 for record in map(json.loads,frames) if record['method']=='thread/start' and
                       record['params']['cwd']==setup['workspace'])

        def wait_start(setup):
            deadline=time.monotonic()+4
            while not start_count(setup):
                assert time.monotonic()<deadline
                time.sleep(.005)

        try:
            start()
            ref=upload('channel-map.txt',b'Fixture channel map')
            task = action('task.create', conversationOnly=True, requestId='conversation-delete', protocol='custom', goal='Read channel map',
                          answers={'port':'COM1'}, attachments=[ref])
            action('task.get', id=task['id'], expected=404)
            assert not (Path(task['workspace'])/'task.json').exists()
            assert all(t['id'] != task['id'] for t in action('list')['tasks'])
            second=action('task.create', conversationOnly=True, requestId='conversation-delete', protocol='custom',
                          goal='Read channel map', answers={'port':'COM1'}, attachments=[ref], matchSubmission=True)
            assert second['id']==task['id'] and not Path(task['workspace']).exists()
            action('task.update',id=task['id'],threadId='late-client',bindThread=True,expected=404)
            tid = thread(task)
            assert not (Path(task['workspace'])/'task.json').exists()
            storage=home/'plugins'
            state_file=storage/'state.json'
            setup_dir=storage/'conversation-cards'/'plugin-setup'
            assert not json.loads(state_file.read_text())['tasks']
            sidecars=list(setup_dir.glob('*.json'))
            assert len(sidecars)==1 and task['id'] in sidecars[0].read_text()
            assert task['goal'] not in sidecars[0].read_text()
            assert not request('/api/plugins')['tasks'] and not action('list')['tasks']
            assert request('/api/threads',{'pluginTaskId':task['id'],'reuseBound':True})['pluginTask']['threadId']==tid
            print('PASS a draft has no saved record before the conversation opens and binds once on retry',flush=True)
            task = action('task.update', id=task['id'], phase='needs_input',
                          questions=[{'id':'address', 'title':'Which address?'}])
            def absent(task_id):
                return all(t['id'] != task_id for t in action('list')['tasks'])
            request('/api/threads/not-created-by-fixture/delete', {'confirm':True}, expected=502)
            assert action('task.get', id=task['id'])['threadId'] == tid
            delete(tid)
            assert absent(task['id'])
            action('task.update',id=task['id'],threadId=tid,bindThread=True,expected=404)
            assert not sidecars[0].exists()
            assert not request('/api/library',{'action':'detail','id':ref}).get('protected')
            action('task.get', id=task['id'], expected=404)
            assert not (Path(task['workspace'])/'task.json').exists()
            delete(tid)
            print('PASS confirmed deletion releases conversation state and workspace; refused deletion retains both', flush=True)

            racing=action('task.create',conversationOnly=True,requestId='late-peer-reply',goal='Must follow conversation deletion')
            connection=opening_request(racing)
            wait_start(racing)
            racing_tid='plugin-'+racing['id']
            delete(racing_tid)
            response=connection.getresponse()
            assert response.status==404,response.read()
            connection.close()
            action('task.update',id=racing['id'],threadId=racing_tid,bindThread=True,expected=404)
            assert not Path(racing['workspace']).exists()

            shared=action('task.create',conversationOnly=True,requestId='two-tabs',goal='One conversation across tabs')
            first=opening_request(shared)
            wait_start(shared)
            second=opening_request(shared)
            a=json.loads(first.getresponse().read());b=json.loads(second.getresponse().read())
            first.close();second.close()
            assert a['boundPluginTask']['threadId']==b['pluginTask']['threadId'] and start_count(shared)==1
            delete(a['thread']['id'])

            closed=action('task.create',conversationOnly=True,requestId='closed-tab',goal='Keep the opened chat')
            connection=opening_request(closed)
            wait_start(closed)
            connection.close()
            time.sleep(.8)
            saved=action('task.get',id=closed['id'])
            assert saved['threadId'] and thread(closed)==saved['threadId'] and start_count(closed)==1
            delete(saved['threadId'])
            print('PASS overlapping tabs and disconnects share one connector start, and a late reply cannot revive a deleted chat',flush=True)

            retry=action('task.create',conversationOnly=True,requestId='bind-write-retry',goal='Retry the same chat',attachments=[ref])
            retry_tid='plugin-'+retry['id']
            blocked=setup_dir/(hashlib.sha256(retry_tid.encode()).hexdigest()+'.json.tmp')
            blocked.mkdir()
            request('/api/threads',{'pluginTaskId':retry['id']},expected=503)
            assert not request('/api/library',{'action':'detail','id':ref}).get('protected')
            blocked.rmdir()
            assert thread(retry)==retry_tid and start_count(retry)==1
            delete(retry_tid)
            print('PASS failed confirmation storage releases its new file references and retries the same peer conversation',flush=True)

            abandoned = action('task.create', requestId='abandoned-delete', protocol='custom', goal='Keep after tab disconnects')
            abandoned_tid = thread(abandoned)
            conn = http.client.HTTPConnection('127.0.0.1', port, timeout=3)
            conn.request('POST', '/api/threads/' + abandoned_tid + '/delete', json.dumps({'confirm':True}),
                         {'X-GW-Token':'conversation-fixture','X-GW-Setup':'1','Content-Type':'application/json'})
            deadline = time.monotonic() + .2
            while True:
                frames = [json.loads(line) for line in (home / 'peer.rpc.jsonl').read_text().splitlines()]
                if any(f['method']=='thread/delete' and f['params']['threadId']==abandoned_tid for f in frames):
                    break
                assert time.monotonic() < deadline
                time.sleep(.005)
            conn.close()  # Drop the HTTP reply; the connector notification must finish detaching.
            deadline = time.monotonic() + 3
            while not absent(abandoned['id']):
                assert time.monotonic() < deadline
                time.sleep(.02)
            print('PASS deleted sessions are released even if the browser disconnects before the HTTP reply', flush=True)

            running = action('task.create', conversationOnly=True, requestId='running-conversation', protocol='modbus-tcp',
                             goal='Collect every 0.2 seconds', answers={'address':'127.0.0.1:' + str(meter.port)})
            active_tid=thread(running)
            running = action('native.prepare', taskId=running['id'], definition={'points':[
                {'key':'temperature','name':'Temperature','function':3,'address':0,'type':'float32','byteOrder':'ABCD'}]})
            assert running['phase']=='installed' and running['plugin'] and not action('list')['instances']
            assert action('plugin.get',id=running['plugin'])['definition']['version']=='1.0.0'
            again=action('native.prepare',taskId=running['id'],definition={'points':running['nativeDraft']['points']})
            assert again['plugin']==running['plugin'] and again['phase']=='installed'
            config=running['setup']['config']
            assert config['pollInterval']==.2
            config['timeoutMs']=4200
            running = action('task.activate', id=running['id'], revision=running['setup']['revision'],
                             config=config, name='Meter A', start=True)
            before = action('list')
            deadline = time.monotonic() + 5
            while meter.reads < 2:
                assert time.monotonic() < deadline
                time.sleep(.02)
            reads = meter.reads
            delete(active_tid)
            action('task.get', id=running['id'], expected=404)
            assert not Path(running['workspace']).exists()
            after = action('list')
            assert after['plugins'] == before['plugins'] and after['instances'] == before['instances']
            deadline = time.monotonic() + 5
            while meter.reads <= reads:
                assert time.monotonic() < deadline
                time.sleep(.02)
            # A new conversation edits the installed definition using its existing identity.
            installed=next(p for p in after['plugins'] if p['id']==running['plugin'])
            def devices():
                return [(i['id'],i['name'],i['config'],i['enabled']) for i in action('list')['instances']]
            edit_tid=request('/api/threads',{})['thread']['id']
            request('/api/threads/'+edit_tid+'/turns',{'text':'Rename temperature','resources':[{'kind':'plugin','id':installed['id']}]})
            frames=[json.loads(line) for line in (home/'peer.rpc.jsonl').read_text().splitlines()]
            turns=[f['params'] for f in frames if f['method']=='turn/start' and f['params']['threadId']==edit_tid]
            context=next(x['text'] for x in turns[-1]['input'] if x.get('text','').startswith('[GW-AGENT plugin devices v1]'))
            assert json.loads(context.split('\n',1)[1])['plugins'][0]['pluginId']==installed['id']
            assert 'pluginTask' not in request('/api/threads/'+edit_tid+'/items')
            base=action('plugin.get',id=installed['id'])
            definition=base['definition']
            definition['version']='1.0.1'
            definition['points'][0]['name']='Updated temperature'
            one=devices()
            action('native.save',definition=definition,baseHash=base['baseHash'])
            action('native.save',definition=definition,baseHash=base['baseHash'])
            assert devices()==one and action('list')['tasks']==[]
            action('native.save',expected=409,definition=dict(definition,version='1.2.0'),baseHash=base['baseHash'])
            other_config=dict(config,pollInterval=8,unitId=2)
            action('instance.save',plugin=installed['id'],name='Meter B',config=other_config)
            both=devices()
            base2=action('plugin.get',id=installed['id'])
            definition['version']='1.0.2'
            definition['points'].append(dict(definition['points'][0],address=2,key='outside',name='Outside'))
            action('native.save',definition=definition,baseHash=base2['baseHash'])
            assert len(both)==2 and devices()==both
            creation=action('task.create',conversationOnly=True,requestId='create-only',protocol='modbus-tcp',goal='Create a separate plugin')
            thread(creation)
            action('native.prepare',expected=409,taskId=creation['id'],definition=definition)
            updated=action('list')
            assert len(updated['instances'])==2
            changed=next(p for p in updated['plugins'] if p['id']==installed['id'])
            assert changed['version']=='1.0.2' and changed['points'][1]['key']=='outside' and changed['points'][0]['name']=='Updated temperature'
            assert updated['instances'][0]['config']==before['instances'][0]['config'] and updated['instances'][0]['enabled']
            reads=meter.reads
            deadline=time.monotonic()+5
            while meter.reads<=reads:
                assert time.monotonic()<deadline
                time.sleep(.02)
            sample=action('call',id=running['setup']['instanceId'],tool='read_status',arguments={})
            assert [row['value'] for row in sample['channels']]==[25.5,18.25]
            unopened=action('task.create',conversationOnly=True,requestId='unopened',goal='Transient input')
            shared_file=upload('shared.txt',b'Shared attachment')
            legacy=action('task.create',requestId='unbound-old-firmware',goal='Offline original',attachments=[ref,shared_file])
            assert not request('/api/library',{'action':'detail','id':ref}).get('protected')
            orphan=Path(unopened['workspace'])
            assert not orphan.exists()
            keep=orphan.parent/('1'*32)
            keep.mkdir();(keep/'source.c').write_text('fixture')
            migrated=action('task.create',requestId='bound-old-firmware',goal='Unique legacy prompt',protocol='custom',attachments=[shared_file])
            migrated_tid=request('/api/threads',{})['thread']['id']
            migrated['threadId']=migrated_tid
            nonce=hashlib.sha256((migrated_tid+'/turn-1/service').encode()).hexdigest()
            service=action('task.create',requestId=nonce,goal='Set up a service',protocol='mqtt-broker')
            service['threadId']=migrated_tid
            in_flight=opening_request(unopened)
            wait_start(unopened)
            assert orphan.is_dir() and not any(orphan.iterdir())
            stop()
            in_flight.close()
            old=json.loads(state_file.read_text());assert not old['tasks']
            old['schema']=2;legacy['phase']='installed';legacy['plugin']=installed['id']
            for record in (legacy,migrated,service):
                for key in ('messageContext','setup','conversationOnly','goalHash','createOnly'):record.pop(key,None)
                old['tasks'].append(record)
                Path(record['workspace'],'task.json').write_text(json.dumps(record))
            state_file.write_text(json.dumps(old))
            card={'id':'old-service','threadId':migrated_tid,'turnKey':'turn-1','key':'service',
                  'revision':1,'createdAt':1,'updatedAt':1,'operations':[],'history':{},'bindings':{},
                  'spec':{'schemaVersion':1,'title':'Service','blocks':[{'id':'service','type':'service','taskId':service['id']}]}}
            (setup_dir.parent/'cards.json').write_text(json.dumps({'version':1,'cards':[card]}))
            start()
            action('task.get',id=racing['id'],expected=404)
            assert not orphan.exists() and (keep/'source.c').exists()
            assert not (Path(legacy['workspace'])/'task.json').exists()
            assert not request('/api/library',{'action':'detail','id':ref}).get('protected')
            request('/api/library',{'action':'delete','id':ref,'confirm':True})
            assert not (Path(migrated['workspace'])/'task.json').exists()
            assert action('task.get',id=migrated['id'])['threadId']==migrated_tid
            assert action('task.get',id=service['id'])['serviceCard']
            assert request('/api/threads/'+migrated_tid+'/items')['pluginTask']['id']==migrated['id']
            detail=request('/api/library',{'action':'detail','id':shared_file})
            assert detail['protected'] and [(r['kind'],r['owner']) for r in detail['references']]==[('thread',migrated_tid)]
            delete(migrated_tid)
            assert not request('/api/library',{'action':'detail','id':shared_file}).get('protected')
            assert not json.loads(state_file.read_text())['tasks']
            assert 'Unique legacy prompt' not in ''.join(p.read_text() for p in setup_dir.glob('*.json'))
            assert json.loads(state_file.read_text())['schema']==4
            assert action('plugin.get',id=installed['id'])['definition']['version']=='1.0.2' and devices()==both
            assert 'pluginTask' not in request('/api/threads/'+edit_tid+'/items')
            action('task.update',id=task['id'],threadId=tid,bindThread=True,expected=404)
            action('task.get',id=task['id'],expected=404)
            assert absent(unopened['id'])
            request('/api/threads', {'pluginTaskId':unopened['id']}, expected=404)
            assert not (Path(unopened['workspace'])/'task.json').exists()
            assert absent(running['id']) and absent(task['id']) and absent(abandoned['id'])
            action('instance.stop', id=running['setup']['instanceId'])
            if Path(env.get('GW_PLUGIN_CC','/usr/bin/clang')).is_file():
                custom=action('task.create',conversationOnly=True,requestId='custom-auto-install',protocol='custom',goal='Build the SDK example')
                custom_tid=thread(custom)
                folder=Path(custom['workspace'])/'package';shutil.copytree(ROOT/'sdk/example',folder)
                plugin_id=json.loads((folder/'gateway-plugin.json').read_text())['id']
                for step in ('build','test'):
                    subprocess.run([str(ROOT/'gw-agent'),'--plugin',step,str(folder)],env=env,check=True,stdout=subprocess.DEVNULL,timeout=60)
                assert action('task.get',id=custom['id'])['phase']=='installed'
                assert action('plugin.get',id=plugin_id)['definition']['id']==plugin_id
                assert not any(i['plugin']==plugin_id for i in action('list')['instances'])
                delete(custom_tid)
                assert action('plugin.get',id=plugin_id)['definition']['id']==plugin_id
                base=action('plugin.get',id=plugin_id)
                # Use the same private directory layout as the ordinary workspace-write chat.
                temp=Path(subprocess.check_output(['mktemp','-d','/tmp/gw-plugin-edit-XXXXXXXXXXXX'],text=True).strip())
                try:
                    for item in Path(base['directory']).iterdir():
                        if item.is_dir():shutil.copytree(item,temp/item.name)
                        else:shutil.copy2(item,temp/item.name)
                    manifest=temp/'gateway-plugin.json';data=json.loads(manifest.read_text());data.update(name='Edited custom package',version='1.1.0');manifest.write_text(json.dumps(data))
                    for step in ('build','test'):
                        subprocess.run([str(ROOT/'gw-agent'),'--plugin',step,str(temp)],env=env,check=True,stdout=subprocess.DEVNULL,timeout=60)
                    action('install',directory=str(temp),id='different-plugin',baseHash=base['baseHash'],expected=409)
                    action('install',directory=str(temp),id=plugin_id,expected=400)
                    action('install',directory=str(temp),id=plugin_id,baseHash=base['baseHash'])
                    action('install',directory=str(temp),id=plugin_id,baseHash=base['baseHash'])
                    assert action('plugin.get',id=plugin_id)['definition']['version']=='1.1.0'
                finally:
                    shutil.rmtree(temp)
                print('PASS custom creation and ordinary chat edits build, simulate and install with zero devices',flush=True)
            print('PASS existing acquisition survives deletion, a fresh conversation edits the same installed plugin, and cleanup survives restart', flush=True)
            check_package_edits(action,thread,home)
            check_migration(action,thread,request,delete,stop,start,home)
            check_install_limit(action,home)
        except BaseException:
            log.flush();log.seek(0)
            print(log.read()[-6000:], flush=True)
            raise
        finally:
            stop()
            meter.close()
            log.close()


if __name__ == '__main__':
    main()
