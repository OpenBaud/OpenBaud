"""Native Codex + real HTTP/storage/runtime. HOME, ports and all device I/O isolated."""
import concurrent.futures, hashlib, io, json, os, select, shutil, signal, socket, subprocess, tarfile, tempfile, time, urllib.error, urllib.request
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]

def port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1',0));return sock.getsockname()[1]

with tempfile.TemporaryDirectory(prefix='gw-plugins-',dir=ROOT/'.build') as temporary:
    home=Path(temporary);(home/'.codex').mkdir();runtime=home/'gateway';number=port()
    (home/'device-type').write_text('fixture')
    (home/'device-config').write_text(json.dumps({'fixture':{'file-map':{'COM4':'/dev/ttyS9','COM2':'/dev/ttyS3','COM5':'/dev/ttyACM0','PPPoE':'/dev/ttyUSB1'}}}))
    env=dict(os.environ,HOME=str(home),CODEX_HOME=str(home/'.codex'),GW_PLUGIN_USER_HOME=str(home),GW_PLUGIN_HOME=str(runtime),
             GW_DEVICE_CONFIG=str(home/'device-config'),GW_DEVICE_TYPE=str(home/'device-type'),
             GW_UPLOAD_DIR=str(home/'uploads'),GW_TOKEN='fixture-plugin-token',GW_PLUGIN_SDK=str(ROOT/'sdk'),GW_PLUGIN_URL=f'http://127.0.0.1:{number}/api/plugins')
    process=subprocess.Popen([str(ROOT/'tests/httpd_fixture'),str(number)],env=env,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
    def http(path='/api/plugins',body=None,setup=True,token=True):
        headers={'Content-Type':'application/json'}
        if setup:headers['X-GW-Setup']='1'
        if token:headers['X-GW-Token']='fixture-plugin-token'
        req=urllib.request.Request(f'http://127.0.0.1:{number}'+path,data=None if body is None else body if isinstance(body,bytes) else json.dumps(body).encode(),headers=headers)
        try:
            with urllib.request.urlopen(req,timeout=25) as r:return r.status,json.load(r)
        except urllib.error.HTTPError as e:return e.code,json.load(e)
    def action(action,expected=200,**kw):
        code,data=http(body=dict(action=action,**kw));assert code==expected,(action,code,data);return data
    def cli(*args):
        p=subprocess.run([str(ROOT/'gw-agent'),'--plugin',*args],env=env,text=True,capture_output=True,timeout=65)
        assert p.returncode==0,(args,p.stdout,p.stderr);return json.loads(p.stdout) if p.stdout.strip() else None
    def native(*args):
        p=subprocess.run(['/usr/local/bin/codex','plugin',*args,'--json'],env=env,text=True,capture_output=True,timeout=20)
        assert p.returncode==0,(args,p.stderr);return json.loads(p.stdout)
    try:
        for _ in range(100):
            try:
                if http()[0]==200:break
            except OSError:time.sleep(.05)
        else:raise AssertionError('fixture did not start')
        assert http(body={'action':'list'},setup=False)[0]==403
        assert http(token=False)[0]==401
        listing=action('list')
        assert listing['serialMappingStatus']=='ready'
        assert [(p['name'],p['path']) for p in listing['serialPortOptions']]==[('COM2','/dev/ttyS3'),('COM4','/dev/ttyS9'),('COM5','/dev/ttyACM0')]
        serial_task=action('task.create',requestId='serial-com-task',goal='Read a meter on COM2',answers={'connection':'serial','port':'COM2'})
        assert serial_task['answers']['port']=='COM2' and not Path(serial_task['workspace'],'task.json').exists()
        print('PASS board COM mapping exposed through API and persisted task answers',flush=True)
        doc=b'Creation-only protocol reference; runtime must not need this file.'
        creation_document=http('/api/uploads',{'name':'creation-reference.txt','size':len(doc),'mime':'text/plain'})[1]['id']
        assert http('/api/uploads/'+creation_document+'/0',doc)[0]==200
        assert http('/api/uploads/'+creation_document+'/complete',{})[0]==200
        task=action('task.create',requestId='same-request',goal='Decode a custom framed device',answers={'connection':'network'},attachments=[creation_document])
        assert action('task.create',requestId='same-request',goal='retry')['id']==task['id']
        assert not Path(task['workspace'],'task.json').exists()
        assert http('/api/threads',{'pluginTaskId':task['id']})[1]['thread']['id']=='fixture'
        pkg=Path(task['workspace'])/'package';shutil.copytree(ROOT/'sdk/example',pkg)
        assert cli('build',str(pkg))['moduleValidated']
        progress=action('task.get',id=task['id'])
        assert progress['phase']=='working' and progress['buildEvidence']['compiled'] and 'operation' not in progress
        original_source=(pkg/'main.c').read_text();original_tests=(pkg/'tests.json').read_text()
        (pkg/'main.c').write_text('this is invalid C;')
        failed=subprocess.run([str(ROOT/'gw-agent'),'--plugin','build',str(pkg)],env=env,capture_output=True,timeout=65)
        assert failed.returncode and action('task.get',id=task['id'])['phase']=='failed'
        assert not (pkg/'build.json').exists() and not (pkg/'test-report.json').exists()
        action('install',expected=422,directory=str(pkg))
        (pkg/'main.c').write_text(original_source);cli('build',str(pkg))
        wrong=json.loads(original_tests);wrong['cases'][0]['expected']=[];(pkg/'tests.json').write_text(json.dumps(wrong))
        failed=subprocess.run([str(ROOT/'gw-agent'),'--plugin','test',str(pkg)],env=env,capture_output=True,timeout=65)
        assert failed.returncode and action('task.get',id=task['id'])['phase']=='failed'
        (pkg/'tests.json').write_text(original_tests)
        assert cli('test',str(pkg))['simulationPassed']
        progress=action('task.get',id=task['id'])
        assert progress['phase']=='ready' and progress['testEvidence']['simulationPassed']
        # A previously passing report (or forged pass flag) cannot bypass installation tests.
        (pkg/'tests.json').write_text(json.dumps(wrong))
        action('install',expected=422,directory=str(pkg))
        assert not action('list')['plugins'] and action('task.get',id=task['id'])['phase']=='failed'
        (pkg/'tests.json').unlink();action('install',expected=422,directory=str(pkg))
        (pkg/'tests.json').write_text(original_tests)
        assert not list((runtime/'incoming').glob('verify-*')),'private verification snapshots leaked'
        # Operations have an identity: concurrent starts and late completion are rejected.
        op=action('task.operation',directory=str(pkg),stage='build')['operation']
        action('task.operation',expected=409,directory=str(pkg),stage='test')
        action('task.update',expected=409,id=task['id'],phase='working')
        action('task.operation',directory=str(pkg),stage='build',operation=op,success=False)
        action('task.operation',expected=409,directory=str(pkg),stage='build',operation=op,success=True)
        action('task.update',expected=409,id=task['id'],phase='ready')
        installed=cli('install',str(pkg));name=installed['id'];market=installed['marketplace']
        progress=action('task.get',id=task['id'])
        assert progress['phase']=='installed' and progress['plugin']==name
        detail=http('/api/library',{'action':'detail','id':creation_document})[1]
        assert not detail.get('protected') and not detail['references']
        assert http('/api/library',{'action':'delete','id':creation_document,'confirm':True})[0]==200
        assert http('/api/uploads/'+creation_document+'/content')[0]==404
        assert action('task.get',id=task['id'])['references'][0]['deleted'] is True
        print('PASS installed executable plugin remains independent after confirmed deletion of its creation document',flush=True)
        print('PASS automatic build/test/install phases, failure reporting, stale-report rejection and operation conflicts',flush=True)
        listed=native('list')['installed'];assert any(x['name']==name for x in listed)
        print('PASS saved task, isolated build/simulation, actual native install and HTTP authorization',flush=True)
        sock=socket.socket(socket.AF_INET,socket.SOCK_DGRAM);sock.bind(('127.0.0.1',0));sock.settimeout(3)
        config={'channels':{'device':{'transport':'udp','host':'127.0.0.1','port':sock.getsockname()[1]}}}
        instance=action('instance.save',plugin=name,name='Test sensor',enabled=True,config=config)
        ident=instance['id'];frame,peer=sock.recvfrom(8192);assert frame==bytes.fromhex('550154')
        sock.sendto(bytes.fromhex('aa2a80'),peer);time.sleep(.2)
        listing=action('list');assert next(r for r in listing['runtime'] if r['id']==ident)['data']=={'value':42}
        assert action('call',id=ident,tool='has_data',arguments={})=={'hasData':True}
        init=http('/api/plugins/mcp',{'jsonrpc':'2.0','id':1,'method':'initialize','params':{'protocolVersion':'2025-03-26'}})[1]
        assert init['result']['serverInfo']['name']=='gateway-plugins'
        tools=http('/api/plugins/mcp',{'jsonrpc':'2.0','id':2,'method':'tools/list'})[1]
        assert tools['result']['tools'][0]['name']=='gateway_plugins'
        result=http('/api/plugins/mcp',{'jsonrpc':'2.0','id':3,'method':'tools/call','params':{'name':'gateway_plugins','arguments':{'action':'call','id':ident,'tool':'has_data','arguments':{}}}})[1]
        assert not result['result']['isError']
        print('PASS actual UDP transport, decoded data and MCP device tool',flush=True)
        # Native Codex itself must discover the Skill and initialize bundled MCP.
        builder=home/'plugins/gateway-plugin-builder';shutil.copytree(ROOT/'plugins/gateway-plugin-builder',builder)
        mcp=json.loads((builder/'.mcp.json').read_text());mcp['mcpServers']['gateway']['url']=f'http://127.0.0.1:{number}/api/plugins/mcp';(builder/'.mcp.json').write_text(json.dumps(mcp))
        catalog=home/'.agents/plugins/marketplace.json';catalog_data=json.loads(catalog.read_text())
        catalog_data['plugins'].append({'name':'gateway-plugin-builder','source':{'source':'local','path':'./plugins/gateway-plugin-builder'},'policy':{'installation':'AVAILABLE','authentication':'ON_INSTALL'},'category':'Productivity'});catalog.write_text(json.dumps(catalog_data))
        native('add','gateway-plugin-builder@'+market)
        codex=subprocess.Popen(['/usr/local/bin/codex','app-server','--listen','stdio://'],cwd=home,env=env,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,bufsize=0)
        def rpc(ident,method,params):
            codex.stdin.write((json.dumps({'jsonrpc':'2.0','id':ident,'method':method,'params':params})+'\n').encode());codex.stdin.flush()
            deadline=time.monotonic()+25
            buffer=b''
            while time.monotonic()<deadline:
                if not select.select([codex.stdout],[],[],1)[0]:continue
                while True:
                    byte=os.read(codex.stdout.fileno(),1)
                    if not byte:raise AssertionError('Codex app-server exited')
                    if byte==b'\n':break
                    buffer+=byte
                response=json.loads(buffer);buffer=b''
                if response.get('id')==ident:return response
            raise AssertionError('Codex RPC timeout '+method)
        try:
            assert 'result' in rpc(1,'initialize',{'clientInfo':{'name':'gateway-plugin-test','version':'1'},'capabilities':{'experimentalApi':True}})
            codex.stdin.write(b'{"jsonrpc":"2.0","method":"initialized","params":{}}\n')
            statuses=rpc(2,'mcpServerStatus/list',{})
            assert 'gateway_plugins' in json.dumps(statuses),statuses
            skills=rpc(3,'skills/list',{'cwds':[str(home)],'forceReload':True})
            assert 'gateway-plugin-builder' in json.dumps(skills),skills
            print('PASS real Codex discovers native builder Skill and connects bundled HTTP MCP',flush=True)
        finally:
            codex.terminate();codex.wait(timeout=10);codex.stdin.close();codex.stdout.close();codex.stderr.close()
        # Rebuild an unforeseen new implementation without rebuilding the host.
        original=(pkg/'main.c').read_text();(pkg/'main.c').write_text(original.replace('latest=frame[1];','latest=frame[1]+1;'))
        descriptor=json.loads((pkg/'gateway-plugin.json').read_text());descriptor['version']='1.0.1';(pkg/'gateway-plugin.json').write_text(json.dumps(descriptor))
        upgraded_tests=json.loads(original_tests)
        for case in upgraded_tests['cases']:
            for entry in case['expected']:
                if entry['op']=='publish':entry['value']['value']+=1
        (pkg/'tests.json').write_text(json.dumps(upgraded_tests))
        cli('build',str(pkg));action('install',directory=str(pkg),baseHash=action('plugin.get',id=name)['baseHash']);sock.recvfrom(8192)
        assert action('list')['plugins'][0]['version']=='1.0.1'
        action('rollback',id=name);sock.recvfrom(8192)
        assert action('list')['plugins'][0]['version']=='1.0.0'
        native('remove',f'{name}@{market}');action('refresh');time.sleep(.15)
        assert next(r for r in action('list')['runtime'] if r['id']==ident)['phase']=='stopped'
        print('PASS independent upgrade/rollback; direct native uninstall stops resources',flush=True)
        # Native install first: discovery reads installed cache, not arbitrary workspace changes.
        external=home/'plugins'/'native-device';shutil.copytree(ROOT/'sdk/example',external)
        manifest=json.loads((external/'.codex-plugin/plugin.json').read_text());manifest['name']='native-device';(external/'.codex-plugin/plugin.json').write_text(json.dumps(manifest))
        descriptor=json.loads((external/'gateway-plugin.json').read_text());descriptor['id']='native-device';(external/'gateway-plugin.json').write_text(json.dumps(descriptor))
        cli('build',str(external));catalog=home/'.agents/plugins/marketplace.json';j=json.loads(catalog.read_text());j['plugins'].append({'name':'native-device','source':{'source':'local','path':'./plugins/native-device'},'policy':{'installation':'AVAILABLE','authentication':'ON_INSTALL'},'category':'Productivity'});catalog.write_text(json.dumps(j))
        native('add',f'native-device@{market}');action('refresh')
        assert any(p['id']=='native-device' and p['installed'] for p in action('list')['plugins'])
        assert action('install',expected=400,directory='/tmp')
        print('PASS discovery after native installation and workspace confinement',flush=True)
        def upload_archive(content):
            ident=http('/api/uploads',{'name':'fixture.tar.gz','size':len(content),'mime':'application/gzip'})[1]['id']
            for offset in range(0,len(content),48*1024):assert http('/api/uploads/'+ident+'/'+str(offset),content[offset:offset+48*1024])[0]==200
            assert http('/api/uploads/'+ident+'/complete',{})[0]==200
            return ident
        for kind in ('traversal','symlink','oversize'):
            stream=io.BytesIO()
            with tarfile.open(fileobj=stream,mode='w:gz',format=tarfile.USTAR_FORMAT) as archive:
                entry=tarfile.TarInfo('../escape' if kind=='traversal' else 'module.wasm')
                if kind=='symlink':entry.type=tarfile.SYMTYPE;entry.linkname='/etc/passwd'
                if kind=='oversize':entry.size=9*1024*1024
                if kind=='oversize':archive.fileobj.write(entry.tobuf(format=tarfile.USTAR_FORMAT))
                else:archive.addfile(entry)
            action('import',expected=422,uploadId=upload_archive(stream.getvalue()))
        stream=io.BytesIO()
        with tarfile.open(fileobj=stream,mode='w:gz',format=tarfile.USTAR_FORMAT) as archive:
            for item in sorted(external.rglob('*')):
                if item.is_file():archive.add(item,arcname=str(item.relative_to(external)),recursive=False)
        action('import',uploadId=upload_archive(stream.getvalue()))
        print('PASS padded tar import; traversal, links and inflated size rejected',flush=True)
        def download(path,token=True):
            request=urllib.request.Request(f'http://127.0.0.1:{number}'+path,headers={'X-GW-Token':'fixture-plugin-token'} if token else {})
            try:
                with urllib.request.urlopen(request,timeout=25) as r:return r.status,r.read(),r.headers
            except urllib.error.HTTPError as e:return e.code,e.read(),e.headers
        installed=next(p for p in json.loads((runtime/'state.json').read_text())['plugins'] if p['id']=='native-device')
        code,package,headers=download('/api/plugins/native-device/package')
        assert code==200 and headers['Content-Disposition']=='attachment' and package[:2]==b'\x1f\x8b',(code,dict(headers))
        with tarfile.open(fileobj=io.BytesIO(package),mode='r:gz') as archive:
            members=archive.getmembers()
            assert members and all(m.isfile() and m.mode==0o600 and m.mtime==0 and not m.name.startswith('/') and '..' not in m.name.split('/') for m in members)
            exported={m.name:archive.extractfile(m).read() for m in members}
        folder=Path(installed['directory'])
        assert exported=={str(p.relative_to(folder)):p.read_bytes() for p in folder.rglob('*') if p.is_file()},sorted(exported)
        assert 'gateway-plugin.json' in exported and any(name.startswith('.codex-plugin/') for name in exported)
        assert download('/api/plugins/native-device/package',token=False)[0]==401
        for missing in ('unknown-plugin','Native-Device','a'*65):
            code,body,_=download('/api/plugins/'+missing+'/package');assert code==404 and json.loads(body)['error']=='插件不存在或未安装',(missing,code,body)
        assert not list((runtime/'incoming').glob('export-*')),'export archives are unlinked once opened'
        again=action('import',uploadId=upload_archive(package))
        assert again['id']=='native-device' and again['version']==installed['version'] and again['installed'],again
        assert any(p['id']=='native-device' and p['installed'] for p in action('list')['plugins'])
        print('PASS export streams the installed package as an import-ready archive (same files, regular, mode 0600, mtime 0) that imports again; unknown, malformed and unauthenticated requests refused',flush=True)
        # history18: the model-facing list is a summary; the page (no view) keeps the full list.
        def mcp_plugins(arguments):
            code,reply=http('/api/plugins/mcp',{'jsonrpc':'2.0','id':9,'method':'tools/call','params':{'name':'gateway_plugins','arguments':arguments}})
            assert code==200,(code,reply);return reply['result']['isError'],json.loads(reply['result']['content'][0]['text'])
        full=action('list');error,summary=mcp_plugins({'action':'list'})
        assert not error and summary['view']=='summary' and 'view' not in full and len(json.dumps(summary))*2<len(json.dumps(full)),(len(json.dumps(summary)),len(json.dumps(full)))
        assert [x['id'] for x in summary['protocols']]==[x['id'] for x in full['protocols']] and all(isinstance(x['configSchema'],str) for x in summary['protocols'])
        assert {x['id'] for x in summary['plugins']}=={x['id'] for x in full['plugins'] if x['installed']}
        assert {x['id'] for x in summary['uninstalledPlugins']}=={x['id'] for x in full['plugins'] if not x['installed']}
        assert all('configSchema' not in x and 'points' not in x and 'tools' in x for x in summary['plugins'])
        assert summary['instances']==full['instances'] and all('data' not in x for x in summary['runtime'])
        assert [t['id'] for t in summary['tasks']]==[t['id'] for t in full['tasks']] and all(len(t['goal'])<=241 and 'answers' not in t and 'setup' not in t for t in summary['tasks'])
        assert summary['serialPortOptions']==full['serialPortOptions'] and 'serialPorts' not in summary and 'task.get' in summary['more']
        error,one=mcp_plugins({'action':'list','protocol':'modbus-rtu'})
        assert not error and one['protocol']==next(x for x in full['protocols'] if x['id']=='modbus-rtu') and isinstance(one['protocol']['configSchema'],dict)
        error,missing=mcp_plugins({'action':'list','protocol':'no-such-protocol'});assert error and missing['error']=='协议不存在'
        error,again=mcp_plugins({'action':'list','view':'full'});assert not error and json.dumps(again['protocols'])==json.dumps(full['protocols']) and 'view' not in again
        assert cli('list')['view']=='summary' and 'view' not in cli('request',json.dumps({'action':'list','view':'full'}))
        tools=http('/api/plugins/mcp',{'jsonrpc':'2.0','id':10,'method':'tools/list'})[1]['result']['tools'];described={t['name']:t['description'] for t in tools}
        assert 'view=full' in described['gateway_plugins'] and 'protocol=<id>' in described['gateway_plugins']
        assert 'confirm with actionId only after the user validates their connection' in described['gateway_lanbridge'] and 'Never auto-confirm' in described['gateway_lanbridge']
        assert 'action=summary' in described['gateway_history'] and 'never invent readings' in described['gateway_history']
        assert len(json.dumps(tools,ensure_ascii=False,separators=(',',':')))<4500,len(json.dumps(tools,ensure_ascii=False,separators=(',',':')))
        print('PASS model-facing list summary (MCP and CLI), one protocol on request, full list for the page and view=full; trimmed tool descriptions keep their safety rules',flush=True)
        content=b"Holding registers 0-1: temperature, float32 ABCD."
        uid=http('/api/uploads',{'name':'registers.txt','size':len(content),'mime':'text/plain'})[1]['id']
        assert http('/api/uploads/'+uid+'/0',content)[0]==200
        assert http('/api/uploads/'+uid+'/complete',{})[0]==200
        docs=action('task.create',requestId='documents-only-task',attachments=[uid],goal='   ',locale='en-US')
        assert docs['documentsOnly'] is True and docs['goal'].startswith('Analyze the uploaded')
        assert docs['references'][0]['name']=='registers.txt' and Path(docs['references'][0]['path']).read_bytes()==content
        assert not Path(docs['workspace'],'task.json').exists() and action('task.get',id=docs['id'])['documentsOnly']
        assert action('task.create',requestId='documents-only-task',attachments=[uid])['id']==docs['id']
        action('task.create',expected=400,requestId='empty-task',goal=' ')
        action('task.create',expected=400,requestId='bad-material',attachments=['unknown-file'])
        print('PASS document-only creation validates uploaded material, records missing goal and reuses the task on retry',flush=True)

        # Run requests while native reconciliation executes on the storage worker.
        def refresh():return action('refresh')
        with concurrent.futures.ThreadPoolExecutor(max_workers=1) as executor:
            future=executor.submit(refresh);durations=[]
            for _ in range(20):
                at=time.monotonic();assert http('/api/status')[0]==200;durations.append(time.monotonic()-at)
            future.result()
        assert max(durations)<.5,durations
        print('PASS HTTP remains responsive during native package work; max %.1f ms'%(max(durations)*1000),flush=True)
        action('uninstall',id='native-device');action('instance.remove',id=ident)
        assert not action('list')['instances'];sock.close()
        # Only conversation-owned progress survives restart.
        action('task.update',id=task['id'],threadId='build-recovery')
        action('task.update',id=serial_task['id'],threadId='serial-recovery')
        action('task.operation',directory=str(pkg),stage='test')
        process.send_signal(signal.SIGTERM);process.wait(timeout=15)
        persisted=json.loads((runtime/'state.json').read_text())
        assert not persisted['tasks']
        sidecar=runtime/'conversation-cards/plugin-setup'/(hashlib.sha256(b'build-recovery').hexdigest()+'.json')
        stored=json.loads(sidecar.read_text());stored['setups'][0]['operation']['startedAt']=time.time()-121
        sidecar.write_text(json.dumps(stored))
        process=subprocess.Popen([str(ROOT/'tests/httpd_fixture'),str(number)],env=env,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
        for _ in range(100):
            try:
                saved=action('list');break
            except OSError:time.sleep(.05)
        assert not saved['tasks']
        assert action('task.get',id=serial_task['id'])['answers']['port']=='COM2'
        recovered=action('task.get',id=task['id'])
        assert recovered['phase']=='failed' and 'operation' not in recovered
        print('PASS uninstall/config cleanup and task persistence across service restart',flush=True)
        definition={'id':'configured-meter','name':'Configured meter','version':'1.0.0','protocol':'modbus-tcp','points':[{'key':'temperature','name':'Temperature','function':3,'address':0,'type':'float32','byteOrder':'ABCD'}]}
        assert action('native.validate',definition=definition)=={'configurationValid':True,'physicalVerified':False}
        identify=action('task.create',requestId='identify-protocol',goal='Identify this device from its manual',protocol='auto',answers={'connection':'network','address':'127.0.0.1'})
        assert identify['protocol']=='auto' and identify['answers']['address']=='127.0.0.1'
        assert action('task.create',requestId='identify-protocol',goal='Retry after lost acknowledgement',protocol='auto')['id']==identify['id']
        action('native.prepare',expected=409,taskId=identify['id'],definition=definition)
        action('native.save',expected=409,taskId=identify['id'],definition=definition)
        undecided=Path(identify['workspace'])/'package';undecided.mkdir()
        action('task.operation',expected=409,directory=str(undecided),stage='build')
        action('install',expected=409,directory=str(undecided))
        for invalid in ('auto','unknown','',None,True,3,{}):
            action('task.update',expected=400,id=identify['id'],protocol=invalid)
        assert action('task.get',id=identify['id'])['protocol']=='auto'
        chosen=action('task.update',id=identify['id'],protocol='modbus-tcp',phase='working',message='Confirmed from the manual',questions=[])
        assert chosen['protocol']=='modbus-tcp' and chosen['answers']==identify['answers']
        assert action('task.get',id=identify['id'])['protocol']=='modbus-tcp'
        assert action('native.prepare',taskId=identify['id'],definition=definition)['phase']=='review'
        action('task.update',expected=409,id=identify['id'],protocol='custom')
        assert action('task.update',id=identify['id'],protocol='modbus-tcp')['protocol']=='modbus-tcp'
        private=action('task.create',requestId='identify-private-protocol',goal='Identify a private protocol',protocol='auto')
        assert action('task.update',id=private['id'],protocol='custom')['protocol']=='custom'
        print('PASS unknown protocol identification, durable selection, immutable confirmed protocol and preselection build/install protection',flush=True)
        native_task=action('task.create',requestId='native-task',goal='Configure meter',protocol='modbus-tcp')
        draft=action('native.prepare',taskId=native_task['id'],definition=definition)
        assert draft['nativeDraft']['points']==definition['points'] and draft['phase']=='needs_input' and not draft['setup']['ready']
        auto_task=action('task.create',requestId='native-auto-metadata',goal='Read another meter',protocol='modbus-tcp')
        automatic={'name':'Generated meter','description':'Generated from confirmed device data','points':definition['points']}
        cfg={'channels':{'device':{'transport':'tcp','host':'127.0.0.1','port':port()}},'unitId':1,'pollInterval':10,'timeoutMs':1000}
        generated=action('native.prepare',taskId=auto_task['id'],definition=automatic,config=cfg)
        assert generated['phase']=='review' and generated['nativeDraft']['id']=='modbus-'+auto_task['id']
        assert generated['nativeDraft']['version']=='1.0.0' and generated['nativeDraft']['protocol']=='modbus-tcp'
        assert generated['nativeConfig']==cfg and generated['questions']==[]
        repeated=action('native.prepare',taskId=auto_task['id'],definition=automatic)
        assert repeated['nativeDraft']['id']==generated['nativeDraft']['id'] and repeated['nativeConfig']==cfg
        action('native.prepare',expected=400,taskId=auto_task['id'],definition=automatic,config={'unitId':1})
        unchanged=action('task.get',id=auto_task['id']);assert unchanged['nativeConfig']==cfg
        assert action('task.get',id=auto_task['id'])['nativeConfig']==cfg
        print('PASS native automatic metadata, confirmed connection preview, stable revisions and invalid config preservation',flush=True)
        assert not any(x['id']==definition['id'] for x in action('list')['plugins'])
        configured=action('native.save',definition=definition,taskId=native_task['id'])
        assert configured['manifest']['runtime']=='native' and not Path(configured['directory'],'module.wasm').exists()
        assert action('task.get',id=native_task['id'])['phase']=='installed'
        native_config={'channels':{'device':{'transport':'tcp','host':'127.0.0.1','port':port()}},'unitId':1,'pollInterval':10,'timeoutMs':300}
        ni=action('instance.save',plugin=definition['id'],name='Native meter',config=native_config,enabled=False)
        action('instance.start',id=ni['id']);action('instance.stop',id=ni['id'])
        bad=dict(definition,points=[dict(definition['points'][0],function=6)])
        action('native.save',expected=400,definition=bad)
        # Hash enforcement applies to configuration packages as well as executable modules.
        path=Path(configured['directory'],'gateway-plugin.json');original=path.read_bytes();path.write_bytes(original+b' ')
        action('instance.start',expected=422,id=ni['id']);path.write_bytes(original)
        definition['version']='1.0.1';definition['points'][0]['scale']=.1
        action('native.save',definition=definition,baseHash=action('plugin.get',id=definition['id'])['baseHash']);action('rollback',id=definition['id'])
        assert next(x for x in action('list')['plugins'] if x['id']==definition['id'])['version']=='1.0.0'
        action('instance.remove',id=ni['id']);action('uninstall',id=definition['id'])
        print('PASS native editable task draft, configuration package install, instance lifecycle, integrity and rollback',flush=True)

        # Modbus RTU dial-in (docs/94): checks across devices on save, batch import, the paged query and port status.
        dial_task=action('task.create',requestId='dialin-task',goal='Meters that dial in',protocol='modbus-dialin')
        dial_def={'id':'dialin-meter','name':'Dial-in meter','version':'1.0.0','protocol':'modbus-dialin','points':[{'key':'temp','name':'Temperature','function':3,'address':0,'type':'int16'}]}
        action('native.prepare',taskId=dial_task['id'],definition=dial_def);action('native.save',definition=dial_def,taskId=dial_task['id'])
        dport=port()
        def dcfg(reg,unit=1,heartbeat=None,listen=None):
            device={'transport':'dialin','port':listen or dport,'registration':reg}
            if heartbeat is not None:device['heartbeat']=heartbeat
            return {'unitId':unit,'pollInterval':10,'timeoutMs':3000,'channels':{'device':device}}
        first=action('instance.save',plugin='dialin-meter',name='Meter 1',enabled=True,config=dcfg('DEV-0001'))
        for bad,message in [(dcfg('DEV-01'),'固定为 8 字节'),(dcfg('DEV-0001'),'重复'),(dcfg('DEV-0001',unit=2,heartbeat='HB'),'心跳包必须一致'),
                            (dcfg('DEV-0002',listen=8080),'8080'),(dcfg('hex:4'),'注册包'),(dcfg('DEV-0002',heartbeat='hex:01'),'站号')]:
            reply=action('instance.save',expected=400,plugin='dialin-meter',name='Bad',enabled=True,config=bad);assert message in reply['error'],(message,reply)
        twin=action('instance.save',plugin='dialin-meter',name='Disabled twin',enabled=False,config=dcfg('DEV-0001'))
        assert '重复' in action('instance.start',expected=400,id=twin['id'])['error'],'enabling checks again'
        action('instance.save',plugin='dialin-meter',name='Meter 1 unit 2',enabled=True,config=dcfg('DEV-0001',unit=2))
        defaults={'port':dport,'pollInterval':10,'timeoutMs':3000}
        rows=[{'name':'Imported %d'%i,'registration':'IMP-%04d'%i,'unitId':1} for i in range(120)]
        failed=action('instance.import',expected=400,plugin='dialin-meter',defaults=defaults,rows=rows+[{'name':'','registration':'IMP-9999'},{'name':'Dup','registration':'IMP-0001'},{'name':'Short','registration':'IMP-1'}])
        assert failed['errorCount']==3 and [e['row'] for e in failed['errors']]==[121,122,123],failed
        assert '固定为 8 字节' in failed['errors'][2]['message'] and len(action('list')['instances'])<10,'nothing is imported from a failing batch'
        assert action('instance.import',plugin='dialin-meter',defaults=defaults,rows=rows,dryRun=True)=={'ok':True,'count':120}
        done=action('instance.import',plugin='dialin-meter',defaults=defaults,rows=rows)
        assert done['created']==120 and done['started']==120 and done['failed']==0,done
        page=action('instances.query',plugin='dialin-meter',limit=50)
        assert page['total']==123 and len(page['rows'])==50 and page['counts']=={'all':123,'online':0,'offline':0,'never':122,'disabled':1},page['counts']
        assert [r['registration'] for r in action('instances.query',plugin='dialin-meter',q='imp-0007')['rows']]==['IMP-0007']
        assert [r['name'] for r in action('instances.query',plugin='dialin-meter',state='disabled')['rows']]==['Disabled twin']
        assert len(action('instances.query',plugin='dialin-meter',limit=50,offset=100)['rows'])==23
        action('instances.query',expected=400,limit=500)
        for _ in range(100):   # devices attach to the engine right after they start
            status=next((p for p in action('dialin.status')['ports'] if p['port']==dport),{})
            if status.get('devices')==122:break
            time.sleep(.05)
        assert status['registrationLength']==8 and status['devices']==122 and status['listening'] and status['online']==0,status
        summary=action('list',view='summary');group=next(g for g in summary['instanceGroups'] if g['plugin']=='dialin-meter')
        assert group['devices']==123 and sum(1 for i in summary['instances'] if i['plugin']=='dialin-meter')==10
        light=action('list',runtimeData='none');full=action('list',runtimeData=[first['id']])
        assert all('channels' not in (r.get('data') or {}) for r in light['runtime'])
        assert next(r for r in full['runtime'] if r['id']==first['id'])['data']['channels'][0]['key']=='temp'
        assert next(r for r in light['runtime'] if r['id']==first['id'])['data']['connection']['state']=='never'
        # A large file comes in parts of one batch: errors number as one file, nothing exists before the commit.
        part1=[{'name':'Part %d'%i,'registration':'PRT-%04d'%i} for i in range(3)]
        part2=[{'name':'Part dup','registration':'PRT-0001'},{'name':'Part 3','registration':'PRT-0003'}]
        before=len(action('list')['instances'])
        assert action('instance.import',plugin='dialin-meter',defaults=defaults,rows=part1,batch={'id':'batch-0001','part':0,'parts':2})['staged']==3
        failed=action('instance.import',expected=400,plugin='dialin-meter',defaults=defaults,rows=part2,batch={'id':'batch-0001','part':1,'parts':2})
        assert [e['row'] for e in failed['errors']]==[4] and '重复' in failed['errors'][0]['message'],failed
        action('instance.import',expected=409,plugin='dialin-meter',batch={'id':'batch-0001','commit':True})
        action('instance.import',expected=409,plugin='dialin-meter',defaults=defaults,rows=part2,batch={'id':'batch-0002','part':1,'parts':2})
        assert len(action('list')['instances'])==before,'a failed batch creates nothing'
        part2[0]['registration']='PRT-0004'
        action('instance.import',plugin='dialin-meter',defaults=defaults,rows=part1,batch={'id':'batch-0003','part':0,'parts':2})
        action('instance.import',plugin='dialin-meter',defaults=defaults,rows=part2,batch={'id':'batch-0003','part':1,'parts':2})
        assert len(action('list')['instances'])==before,'staged parts are not devices yet'
        done=action('instance.import',plugin='dialin-meter',batch={'id':'batch-0003','commit':True})
        assert done['created']==5 and done['started']==5 and len(action('list')['instances'])==before+5
        action('instance.import',expected=409,plugin='dialin-meter',batch={'id':'batch-0003','commit':True})
        # Phase 2: a model's devices switch history together; the dry run says what that costs.
        mine=[i for i in action('list')['instances'] if i['plugin']=='dialin-meter']
        est=action('instances.history',plugin='dialin-meter',enabled=True,dryRun=True)
        assert est['selected']==len(mine) and est['changing']==sum(1 for i in mine if i.get('history') is False) and 'ready' in est['estimate'],est
        assert action('instances.history',plugin='dialin-meter',q='imp-000',enabled=True,dryRun=True)['selected']==10
        assert action('instances.history',plugin='dialin-meter',q='imp-000',enabled=True)['changed']==10
        assert [r['history'] for r in action('instances.query',plugin='dialin-meter',q='imp-000')['rows']]==[True]*10
        recording=[i['id'] for i in action('list')['instances'] if i['plugin']=='dialin-meter' and i.get('history') is True]
        assert len(recording)==10 and action('instances.history',plugin='dialin-meter',q='imp-000',enabled=True)['changed']==0
        assert action('instances.history',plugin='dialin-meter',ids=recording[:3],enabled=False)['changed']==3
        assert sum(1 for i in action('list')['instances'] if i['plugin']=='dialin-meter' and i.get('history') is True)==7
        action('instances.history',expected=400,plugin='dialin-meter',enabled='yes');action('instances.history',expected=404,plugin='nope',enabled=True)
        print('PASS a model\'s devices switch history together, by filter or by id, with a cost estimate first',flush=True)
        for row in action('list')['instances']:
            if row['plugin']=='dialin-meter':action('instance.remove',id=row['id'])
        action('uninstall',id='dialin-meter')
        print('PASS dial-in save checks across devices, all-or-nothing import, paged query, port status and the grouped model list',flush=True)

        # Secure MQTT uses the real catalog/package/configuration/runtime path.
        from test_secure_mqtt import create_ca, issue
        from test_plugin_mqtt import Peer
        import base64
        ca,ca_key=create_ca(home,'ApiMqttRoot');leaf,key=issue(home,'api-localhost',ca,ca_key)
        peer=Peer(leaf,key,will=(b'fixture/status',b'offline',1,True))
        try:
            mqtt_task=action('task.create',requestId='mqtt-task',goal='Receive fixture telemetry',protocol='mqtt-client')
            mqtt_definition={'subscriptions':[{'key':'input','name':'Input','topic':'fixture/incoming','qos':1}],'publications':[{'key':'out','name':'Output','topic':'fixture/outgoing','qos':1}]}
            cfg={'transportSecurity':'tls','channels':{'device':{'transport':'tcp','host':'127.0.0.1','port':peer.port}},'serverName':'localhost','caCertificate':ca.read_text()*4,'keepAlive':1,'timeoutMs':3000,'reconnectMinMs':200,'reconnectMaxMs':1000,'username':'fixture-user'}
            cfg['will']=dict(enabled=True,topic='fixture/status',payload='offline',encoding='utf8',qos=1,retain=True)
            assert len(cfg['caCertificate'])>4096
            draft=action('native.prepare',taskId=mqtt_task['id'],definition=mqtt_definition,config=cfg)
            assert draft['nativeDraft']['protocol']=='mqtt-client' and draft['nativeDraft']['subscriptions']==mqtt_definition['subscriptions']
            assert draft['nativeDraft']['id'].startswith('mqtt-') and [t['name'] for t in draft['nativeDraft']['tools']]==['read_status','mqtt_publish','mqtt_write']
            action('native.prepare',expected=400,taskId=mqtt_task['id'],definition=mqtt_definition,config={**cfg,'password':'fixture-password'})
            assert 'fixture-password' not in json.dumps(action('task.get',id=mqtt_task['id']))
            # Message points (southbound) survive prepare; bad ones are refused before saving.
            south=dict(mqtt_definition,points=[dict(key='temp',name='Temperature',unit='C',subscription='input',path='data.temp',scale=0.1)])
            south_draft=action('native.prepare',taskId=mqtt_task['id'],definition=south,config=cfg)
            assert south_draft['nativeDraft']['points']==south['points'],south_draft['nativeDraft']
            for point in [dict(south['points'][0],subscription='unknown'),dict(south['points'][0],path='data..temp'),dict(south['points'][0],path='values[x]'),
                          dict(south['points'][0],type='string'),dict(south['points'][0],key='bad key'),dict(south['points'][0],writable=True),dict(south['points'][0],scale='2')]:
                action('native.save',expected=400,definition=dict(south_draft['nativeDraft'],points=[point]),taskId=mqtt_task['id'])
            action('native.save',expected=400,definition=dict(south_draft['nativeDraft'],points=[south['points'][0]]*2),taskId=mqtt_task['id'])
            # Writable points: a publication, a template with ${value} (valid JSON when it looks like JSON), 1-15 s readback.
            writer=dict(south['points'][0],writable=True,publication='out',template='{"temp": ${value}, "at": ${timestamp}}',confirmSeconds=5)
            overlap=dict(mqtt_definition,subscriptions=[dict(mqtt_definition['subscriptions'][0],topic='fixture/#')],points=[writer])
            action('native.prepare',expected=400,taskId=mqtt_task['id'],definition=overlap,config=cfg)
            saved=action('native.prepare',taskId=mqtt_task['id'],definition=dict(mqtt_definition,points=[writer,dict(writer,key='plain',template='${value}')]),config=cfg)
            assert saved['nativeDraft']['points'][0]==writer,saved['nativeDraft']['points']
            for point in [dict(writer,publication='unknown'),dict(writer,publication=''),dict(writer,template='{"temp": 1}'),dict(writer,template='{"temp": ${value}'),
                          dict(writer,template='{"temp": ${valu}}'),dict(writer,template='${value}'+'x'*510),dict(writer,confirmSeconds=0),dict(writer,confirmSeconds=16),
                          dict(writer,confirmSeconds=2.5),dict(writer,scale=0),dict(writer,writable='true'),dict(writer,template=7)]:
                action('native.save',expected=400,definition=dict(south_draft['nativeDraft'],points=[point]),taskId=mqtt_task['id'])
            draft=action('native.prepare',taskId=mqtt_task['id'],definition=mqtt_definition,config=cfg)
            package=action('native.save',definition=draft['nativeDraft'],taskId=mqtt_task['id'])
            # Export a runtime-native package, then import it as if an older or a newer gateway had written it
            # (other tool list and config schema): import brings both to this gateway's definitions.
            code,exported,_=download('/api/plugins/'+package['id']+'/package');assert code==200
            with tarfile.open(fileobj=io.BytesIO(exported),mode='r:gz') as archive:
                files={m.name:archive.extractfile(m).read() for m in archive.getmembers()}
            current=json.loads(files['gateway-plugin.json']);assert current['runtime']=='native' and current['protocol']=='mqtt-client'
            for variant in ('older','newer'):
                stale=json.loads(files['gateway-plugin.json'])
                if variant=='older':stale['tools']=stale['tools'][:-1];stale['configSchema']['properties'].pop(sorted(stale['configSchema']['properties'])[-1])
                else:
                    stale['tools'].append({'name':'future_tool','description':'From a newer gateway','inputSchema':{'type':'object','properties':{}}})
                    stale['configSchema']['properties']['futureOption']={'type':'boolean','title':'Future'}
                stream=io.BytesIO()
                with tarfile.open(fileobj=stream,mode='w:gz',format=tarfile.USTAR_FORMAT) as archive:
                    for name,data in sorted({**files,'gateway-plugin.json':json.dumps(stale).encode()}.items()):
                        entry=tarfile.TarInfo(name);entry.size=len(data);archive.addfile(entry,io.BytesIO(data))
                imported=action('import',uploadId=upload_archive(stream.getvalue()))
                assert imported['id']==package['id'] and imported['manifest']['tools']==current['tools'],(variant,imported['manifest'].get('tools'))
                assert imported['manifest']['configSchema']==current['configSchema'],variant
            print('PASS runtime-native packages exported by older or newer gateways import with this gateway\'s tool list and config schema',flush=True)
            action('instance.save',expected=400,plugin=package['id'],name='Bad CA',enabled=False,config={**cfg,'caCertificate':'bad-pem'})
            action('instance.save',expected=400,plugin=package['id'],name='Bad timeout',enabled=False,config={**cfg,'staleAfter':-1})
            for will in [dict(cfg['will'],topic='fixture/+'),dict(cfg['will'],qos=2),dict(cfg['will'],encoding='base64',payload='YR=='),dict(cfg['will'],payload='温'*2731),dict(cfg['will'],enabled='true')]:
                action('instance.save',expected=400,plugin=package['id'],name='Invalid Will',enabled=False,config={**cfg,'will':will})
            device=action('instance.save',plugin=package['id'],name='Encrypted MQTT',enabled=False,config={**cfg,'password':'fixture-password'})
            assert 'password' not in device['config'] and device['config']['passwordSet'] is True
            assert device['config']['will']==cfg['will']
            listing=action('list');assert any(p['id']=='mqtt-client' for p in listing['protocols'])
            public=next(i for i in listing['instances'] if i['id']==device['id'])
            assert 'fixture-password' not in json.dumps(listing)
            public['config']['keepAlive']=2
            device=action('instance.save',id=device['id'],plugin=package['id'],name='Encrypted MQTT',enabled=True,config=public['config'])
            assert device['config']['passwordSet'] is True
            for _ in range(100):
                run=next((r for r in action('list')['runtime'] if r['id']==device['id']),{})
                if run.get('data',{}).get('ok'):break
                time.sleep(.03)
            assert run['data']['tlsAuthenticated'] and run['data']['subscriptionsConfirmed']==1,run
            assert len(peer.client_ids)==1
            binary=bytes(range(256))*32
            result=action('call',id=device['id'],tool='mqtt_publish',arguments={'key':'out','payload':base64.b64encode(binary).decode(),'encoding':'base64'})
            assert result['accepted'] and result['delivery']=='pending_puback'
            for _ in range(100):
                run=action('call',id=device['id'],tool='read_status',arguments={})
                if run.get('lastPublish',{}).get('acknowledged'):break
                time.sleep(.02)
            assert run['lastPublish']['acknowledged'] and peer.publishes[-1]==(b'fixture/outgoing',binary)
            action('instance.stop',id=device['id'])
            for _ in range(100):
                if peer.graceful:break
                time.sleep(.02)
            assert peer.graceful==1
            device=action('instance.save',id=device['id'],plugin=package['id'],name='Encrypted MQTT',enabled=False,config={**public['config'],'clearPassword':True})
            assert device['config']['passwordSet'] is False
            # Northbound reports: the source device and its points are checked on save; deleting the
            # device takes its disk queue with it.
            sensor_points=[dict(south['points'][0],writable=True,publication='out',template='{"temp": ${value}}'),dict(key='shown',name='Shown only',subscription='input',path='data.shown')]
            with_points=action('native.save',definition=dict(draft['nativeDraft'],points=sensor_points),baseHash=action('plugin.get',id=package['id'])['baseHash'],taskId=mqtt_task['id']);assert with_points['id']==package['id']
            sensor=action('instance.save',plugin=package['id'],name='Line sensor',enabled=False,config=cfg);meter='temp'
            report=dict(key='meter',name='Line sensor',instanceId=sensor['id'],points=[meter],topic='plant/meter',qos=1,interval=60,onChange=True,deadband=0.5,
                        template='{"device": "${device}", "at": "${time}", "values": {"%s": ${%s}}}'%(meter,meter))
            reporter=action('instance.save',plugin=package['id'],name='Platform uplink',enabled=False,config={**cfg,'reports':[report],'spoolMb':64})
            assert reporter['config']['reports']==[report] and reporter['config']['spoolMb']==64
            for bad in [dict(report,instanceId='missing-device'),dict(report,instanceId=reporter['id']),dict(report,points=['missing_point']),
                        dict(report,template='{"v": ${nothing}}'),dict(report,template='{"v": ${%s}'%meter),dict(report,template=''),dict(report,template='x'*4097),
                        dict(report,topic='plant/+'),dict(report,interval=0),dict(report,qos=2),dict(report,deadband=-1),dict(report,points=['time']),dict(report,key='bad key')]:
                action('instance.save',expected=400,id=reporter['id'],plugin=package['id'],name='Platform uplink',enabled=False,config={**cfg,'reports':[bad]})
            for config in [{**cfg,'reports':[report]*2},{**cfg,'reports':[dict(report,key='r%d'%i) for i in range(17)]},{**cfg,'reports':[report],'spoolMb':4}]:
                action('instance.save',expected=400,id=reporter['id'],plugin=package['id'],name='Platform uplink',enabled=False,config=config)
            # Phase 2: rules that cover a whole model (docs/94 §15), checked on save.
            model_task=action('task.create',requestId='dialin-model-task',goal='Model-wide rules',protocol='modbus-dialin')
            model_def={'id':'dialin-model','name':'Model meters','version':'1.0.0','protocol':'modbus-dialin','points':[{'key':'temp','name':'T','function':3,'address':0,'type':'int16'},
                       {'key':'setpoint','name':'S','function':3,'address':10,'type':'uint16','writable':True}]}
            action('native.prepare',taskId=model_task['id'],definition=model_def);action('native.save',definition=model_def,taskId=model_task['id'])
            mreport=dict(key='fleet',name='Fleet',model='dialin-model',points=['temp'],topic='plant/${gateway}/${registration}/${unit}/data',qos=1,interval=10,template='{"t": ${temp}, "unit": ${unit}, "d": "${device}"}')
            mcontrol=dict(key='fleetset',name='Fleet set',model='dialin-model',point='setpoint',topic='plant/${gateway}/${registration}/${unit}/set',valuePath='value',
                          replyTopic='plant/${gateway}/${registration}/${unit}/reply',replyTemplate='{"id": "${id}", "result": "${result}", "unit": ${unit}}')
            saved=action('instance.save',id=reporter['id'],plugin=package['id'],name='Platform uplink',enabled=False,config={**cfg,'reports':[mreport],'controls':[mcontrol]})
            assert saved['config']['reports'][0]['model']=='dialin-model' and saved['config']['controls'][0]['model']=='dialin-model'
            for bad in [dict(mreport,model='missing-model'),dict(mreport,points=['nope']),dict(mreport,topic='plant/${gateway}/data'),dict(mreport,instanceId=sensor['id']),
                        dict(mreport,template='{"x": ${nope}}'),dict(mreport,topic='plant/${colour}/data')]:
                action('instance.save',expected=400,id=reporter['id'],plugin=package['id'],name='Platform uplink',enabled=False,config={**cfg,'reports':[bad]})
            for bad in [dict(mcontrol,point='temp'),dict(mcontrol,topic='plant/${gateway}/x${registration}/set'),dict(mcontrol,topic='plant/${gateway}/set'),
                        dict(mcontrol,devicePaths={'colour':'c'}),dict(mcontrol,model='missing-model'),dict(mcontrol,replyTemplate='{"r": "${colour}"}')]:
                action('instance.save',expected=400,id=reporter['id'],plugin=package['id'],name='Platform uplink',enabled=False,config={**cfg,'controls':[bad]})
            by_field=dict(mcontrol,topic='plant/${gateway}/set',devicePaths={'registration':'dtu','unit':'slave'})
            assert action('instance.save',id=reporter['id'],plugin=package['id'],name='Platform uplink',enabled=False,config={**cfg,'controls':[by_field]})['config']['controls'][0]['devicePaths']=={'registration':'dtu','unit':'slave'}
            action('instance.save',expected=400,id=reporter['id'],plugin=package['id'],name='Platform uplink',enabled=False,config={**cfg,'reports':[dict(report,topic='plant/${registration}/x')]})
            action('instance.save',id=reporter['id'],plugin=package['id'],name='Platform uplink',enabled=False,config={**cfg,'reports':[report]})
            action('uninstall',id='dialin-model')
            print('PASS model-wide MQTT reports and controls are checked on save: an installed model, its points, a writable control point, device placeholders on whole levels',flush=True)
            # Platform control: only points opened for writing at their source; rules are checked on save.
            control=dict(key='temp',name='Line temperature',instanceId=sensor['id'],point='temp',topic='plant/${gateway}/+/set',qos=1,valuePath='data.value',
                         match=dict(path='cmd',equals='setTemp'),min=0,max=100,idPath='requestId',timePath='ts',maxAgeSeconds=30,
                         replyTopic='plant/${gateway}/reply',replyQos=1,replyTemplate='{"id": "${id}", "result": "${result}", "reason": "${reason}", "value": ${value}}')
            controlled=action('instance.save',id=reporter['id'],plugin=package['id'],name='Platform uplink',enabled=False,config={**cfg,'reports':[report],'controls':[control]})
            assert controlled['config']['controls']==[control]
            for bad in [dict(control,instanceId='missing-device'),dict(control,instanceId=reporter['id']),dict(control,point='shown'),dict(control,point='missing'),
                        dict(control,topic='plant/#/set'),dict(control,min=10,max=5),dict(control,timePath=''),dict(control,valuePath='a..b'),
                        dict(control,replyTemplate='{"r": "${nope}"}'),dict(control,replyTemplate='{"r": ${value}'),dict(control,replyTopic='plant/+/reply'),
                        dict(control,match=dict(path='cmd')),dict(control,maxAgeSeconds=-1),dict(control,key='bad key')]:
                action('instance.save',expected=400,id=reporter['id'],plugin=package['id'],name='Platform uplink',enabled=False,config={**cfg,'controls':[bad]})
            for config in [{**cfg,'controls':[control]*2},{**cfg,'controls':[dict(control,key='c%d'%i) for i in range(33)]}]:
                action('instance.save',expected=400,id=reporter['id'],plugin=package['id'],name='Platform uplink',enabled=False,config=config)
            assert action('instance.save',id=reporter['id'],plugin=package['id'],name='Platform uplink',enabled=False,config={**cfg,'controls':[dict(control,replyTopic='')]})['config']['controls'][0]['replyTopic']==''
            queue=runtime/'spool'/reporter['id'];queue.mkdir(parents=True);(queue/'0000000000000000.seg').write_bytes(b'')
            action('instance.remove',id=reporter['id']);assert not queue.exists();action('instance.remove',id=sensor['id'])
            action('instance.remove',id=device['id']);action('uninstall',id=package['id'])
            print('PASS native MQTT catalog/draft/install, PEM validation, private password preservation/clear, encrypted instance and confirmed publish',flush=True)
        finally:peer.close()
        # Broker packages use generated metadata and a private service config.
        # Credentials never enter creation tasks, public results, or snapshots.
        from test_mqtt_broker import Client as BrokerClient
        from test_tls_server import context as broker_context
        broker_task=action('task.create',requestId='broker-task',goal='Provide encrypted device messaging',protocol='mqtt-broker')
        broker_draft=action('native.prepare',taskId=broker_task['id'],definition={})['nativeDraft']
        assert broker_draft['protocol']=='mqtt-broker' and broker_draft['id'].startswith('broker-')
        assert 'points' not in broker_draft and 'subscriptions' not in broker_draft
        broker_package=action('native.save',definition=broker_draft,taskId=broker_task['id'])
        broker_cfg={'transportSecurity':'tls','listenAddress':'127.0.0.1','port':port(),'maxConnections':16,'certificate':leaf.read_text(),'privateKey':key.read_text(),
                    'accounts':[{'username':'test-user','password':'test-password','clientPrefix':'device-','publishPrefix':'line/','subscribePrefix':'line/'}]}
        action('native.prepare',expected=400,taskId=broker_task['id'],definition={},config=broker_cfg)
        task_text=json.dumps(action('task.get',id=broker_task['id']));assert 'test-password' not in task_text and 'PRIVATE KEY' not in task_text
        service=action('instance.save',plugin=broker_package['id'],name='Fixture Broker',enabled=False,config=broker_cfg)
        assert service['config']['privateKeySet'] and service['config']['accounts'][0]['passwordSet']
        assert 'privateKey' not in service['config'] and 'password' not in service['config']['accounts'][0]
        public_cfg=service['config'];assert 'test-password' not in json.dumps(action('list'))
        renamed={**public_cfg,'accounts':[{**public_cfg['accounts'][0],'username':'different'}]}
        action('instance.save',expected=400,id=service['id'],plugin=broker_package['id'],name='Fixture Broker',enabled=False,config=renamed)
        trial=action('native.trial',definition=broker_draft,config=public_cfg,instanceId=service['id'])
        for _ in range(100):
            trial_state=action('native.trial.get',id=trial['id'])
            if trial_state.get('phase')!='running':break
            time.sleep(.03)
        assert trial_state['phase']=='trial_success' and trial_state['data']['state']=='configuration_verified'
        with socket.socket() as sock:sock.bind(('127.0.0.1',broker_cfg['port']))
        action('native.trial.stop',id=trial['id'])
        service=action('instance.save',id=service['id'],plugin=broker_package['id'],name='Fixture Broker',enabled=True,config=public_cfg)
        for _ in range(100):
            state=next((r for r in action('list')['runtime'] if r['id']==service['id']),{})
            if state.get('data',{}).get('state')=='listening':break
            time.sleep(.03)
        assert state['data']['state']=='listening',state
        class BrokerHost:pass
        broker_host=BrokerHost();broker_host.port=broker_cfg['port'];broker_host.ctx=broker_context(ca);broker_host.clients=[]
        wire=BrokerClient(broker_host,'device-api');wire.publish('line/api',b'api-QoS2',qos=2);wire.close()
        status=action('call',id=service['id'],tool='read_status',arguments={});assert status['tlsRequired'] and status['protocol']=='mqtt-broker'
        assert 'test-password' not in json.dumps(status) and 'PRIVATE KEY' not in json.dumps(status)
        assert (runtime/'state.json').stat().st_mode&0o777==0o600
        action('instance.stop',id=service['id']);action('instance.remove',id=service['id']);action('uninstall',id=broker_package['id'])
        print('PASS Broker catalog, generated package, task secret refusal, private-key/account preservation, isolated trial, real TLS/QoS2 and service lifecycle',flush=True)
        # Real HTTP/package/schema path, including a 128-point configuration and
        # unsigned/float-sized numeric values beyond the former int32 guard.
        from test_plugin_modbus_server import config as modbus_config, mapping as modbus_mapping, Client as ModbusClient
        server_task=action('task.create',requestId='modbus-server-task',goal='Serve collected registers to the HMI',protocol='modbus-tcp-server')
        server_draft=action('native.prepare',taskId=server_task['id'],definition={})['nativeDraft']
        assert server_draft['protocol']=='modbus-tcp-server' and 'points' not in server_draft
        server_package=action('native.save',definition=server_draft,taskId=server_task['id'])
        server_cfg=modbus_config();server_cfg['mappings']=[modbus_mapping('point_%d'%i,address=i,initial=i) for i in range(127)]
        server_cfg['mappings'].append(dict(modbus_mapping('wide',address=200,type='uint32',initial=4063516280),byteOrder='DCBA'))
        assert len(json.dumps(server_cfg))>8192
        broken={**server_cfg,'mappings':[server_cfg['mappings'][0],server_cfg['mappings'][0]]}
        action('instance.save',expected=400,plugin=server_package['id'],name='Bad mappings',enabled=False,config=broken)
        server_instance=action('instance.save',plugin=server_package['id'],name='Register service',enabled=False,config=server_cfg)
        trial=action('native.trial',definition=server_draft,config=server_cfg)
        # Query immediately, before the throttled catalog snapshot is guaranteed
        # to include this ID. Creation must never be followed by a false 404.
        immediate=action('native.trial.get',id=trial['id']);assert immediate['id']==trial['id'] and immediate['phase'] in ('running','trial_success')
        for _ in range(100):
            trial_state=action('native.trial.get',id=trial['id'])
            if trial_state.get('phase')!='running':break
            time.sleep(.03)
        assert trial_state['phase']=='trial_success' and trial_state['data']['state']=='configuration_verified'
        with socket.socket() as sock:sock.bind(('127.0.0.1',server_cfg['port']))
        action('native.trial.stop',id=trial['id']);action('instance.start',id=server_instance['id'])
        for _ in range(100):
            state=next((r for r in action('list')['runtime'] if r['id']==server_instance['id']),{})
            if state.get('data',{}).get('state')=='listening':break
            time.sleep(.03)
        assert state['data']['state']=='listening',state
        client=ModbusClient(server_cfg['port'])
        try:
            client.call(bytes.fromhex('0300c80002'),bytes.fromhex('0304785634f2'))
            values=[{'key':m['key'],'value':i+1} for i,m in enumerate(server_cfg['mappings'])]
            updated=action('call',id=server_instance['id'],tool='set_values',arguments={'values':values});assert updated['applied'] and updated['updated']==128 and updated['scope']=='local'
            client.call(bytes.fromhex('0300000001'),bytes.fromhex('03020001'))
            action('call',expected=400,id=server_instance['id'],tool='set_values',arguments={'values':[{'key':'point_0','value':999},{'key':'wide','value':1e99}]})
            client.call(bytes.fromhex('0300000001'),bytes.fromhex('03020001'))
            action('call',id=server_instance['id'],tool='set_values',arguments={'values':[{'key':'wide','value':4294967295}]})
            client.call(bytes.fromhex('0300c80002'),bytes.fromhex('0304ffffffff'))
        finally:client.close()
        action('instance.stop',id=server_instance['id']);action('instance.remove',id=server_instance['id']);action('uninstall',id=server_package['id'])
        print('PASS Modbus Server generated package, 128-point config/schema, no-bind trial, real wire reads, uint32 values, atomic tool updates and lifecycle',flush=True)
        rtu_catalog=next(p for p in action('list')['protocols'] if p['id']=='modbus-rtu-slave')
        assert rtu_catalog['connection']=='serial'
        rtu_schema=rtu_catalog['configSchema']['properties']
        assert rtu_schema['path']['format']=='serial-port' and rtu_schema['parity']['default']=='even' and 'listenAddress' not in rtu_schema
        rtu_task=action('task.create',requestId='rtu-slave-task',goal='Serve registers on COM2',protocol='modbus-rtu-slave')
        rtu_draft=action('native.prepare',taskId=rtu_task['id'],definition={})['nativeDraft']
        assert rtu_draft['protocol']=='modbus-rtu-slave' and 'points' not in rtu_draft
        rtu_package=action('native.save',definition=rtu_draft,taskId=rtu_task['id'])
        rtu_cfg=dict(path='COM2',baud=9600,parity='even',stopBits=1,rs485=False,unitId=1,mappings=server_cfg['mappings'])
        rtu_instance=action('instance.save',plugin=rtu_package['id'],name='Serial slave',enabled=False,config=rtu_cfg)
        assert len(json.dumps(rtu_cfg))>8192
        trial=action('native.trial',definition=rtu_draft,config=rtu_cfg)
        assert action('native.trial.get',id=trial['id'])['id']==trial['id']
        for _ in range(100):
            state=action('native.trial.get',id=trial['id'])
            if state['phase']!='running':break
            time.sleep(.03)
        assert state['phase']=='trial_success' and state['data']['path']=='COM2' and state['data']['protocol']=='modbus-rtu-slave'
        action('native.trial.stop',id=trial['id'])
        action('instance.save',expected=400,plugin=rtu_package['id'],name='Invalid slave',enabled=False,config={**rtu_cfg,'unitId':0})
        action('instance.remove',id=rtu_instance['id']);action('uninstall',id=rtu_package['id'])
        print('PASS RTU Slave serial catalog, generated package, 128 mappings and no-open COM validation trial',flush=True)
        from test_plugin_mc import PLC,point as mc_point,config as mc_config
        peer=PLC()
        try:
            peer.words(100,12)
            mc_task=action('task.create',requestId='mc-native-task',goal='Read D100 over MC 3E binary TCP',protocol='melsec-mc')
            mc_draft=action('native.prepare',taskId=mc_task['id'],definition={'points':[mc_point()]},config=mc_config(peer.port))['nativeDraft']
            assert mc_draft['protocol']=='melsec-mc' and mc_draft['id'].startswith('melsec-')
            mc_pkg=action('native.save',definition=mc_draft,taskId=mc_task['id'])
            mc_instance=action('instance.save',plugin=mc_pkg['id'],name='MC fixture PLC',enabled=True,config=mc_config(peer.port))
            for _ in range(150):
                state=next((s for s in action('list')['runtime'] if s['id']==mc_instance['id']),{})
                if state.get('data',{}).get('ok'):break
                time.sleep(.03)
            assert state['data']['channels'][0]['value']==12,state
            written=action('call',id=mc_instance['id'],tool='mc_write',arguments={'values':[{'key':'value','value':123}]});assert written['accepted'] and written['delivery']=='queued'
            for _ in range(150):
                status=action('call',id=mc_instance['id'],tool='read_status',arguments={})
                if status.get('lastWrite',{}).get('delivery')=='plc_acknowledged' and status['channels'][0]['value']==123:break
                time.sleep(.03)
            assert status['lastWrite']['delivery']=='plc_acknowledged' and status['channels'][0]['value']==123,status
            action('call',expected=400,id=mc_instance['id'],tool='mc_write',arguments={'values':[{'key':'value','value':70000}]})
            action('instance.stop',id=mc_instance['id']);action('instance.remove',id=mc_instance['id']);action('uninstall',id=mc_pkg['id'])
            print('PASS MC generated package, schema/config, real 3E TCP polling, typed write acknowledgement/readback and lifecycle',flush=True)
        finally:peer.close()
        from test_plugin_s7 import PLC,point as s7_point,config as s7_config
        peer=PLC()
        try:
            peer.put(0,b'\x00\x0c')
            s7_task=action('task.create',requestId='s7-native-task',goal='Read DB1.DBW0 over classic S7 TCP',protocol='siemens-s7')
            s7_draft=action('native.prepare',taskId=s7_task['id'],definition={'points':[s7_point()]},config=s7_config(peer.port))['nativeDraft']
            assert s7_draft['protocol']=='siemens-s7' and s7_draft['id'].startswith('s7-')
            s7_pkg=action('native.save',definition=s7_draft,taskId=s7_task['id'])
            s7_instance=action('instance.save',plugin=s7_pkg['id'],name='S7 fixture PLC',enabled=True,config=s7_config(peer.port))
            for _ in range(150):
                state=next((s for s in action('list')['runtime'] if s['id']==s7_instance['id']),{})
                if state.get('data',{}).get('ok'):break
                time.sleep(.03)
            assert state['data']['channels'][0]['value']==12,state
            written=action('call',id=s7_instance['id'],tool='s7_write',arguments={'values':[{'key':'value','value':123}]});assert written['accepted'] and written['delivery']=='queued'
            for _ in range(150):
                status=action('call',id=s7_instance['id'],tool='read_status',arguments={})
                if status.get('lastWrite',{}).get('delivery')=='plc_acknowledged' and status['channels'][0]['value']==123:break
                time.sleep(.03)
            assert status['lastWrite']['delivery']=='plc_acknowledged' and status['channels'][0]['value']==123,status
            action('call',expected=400,id=s7_instance['id'],tool='s7_write',arguments={'values':[{'key':'value','value':70000}]})
            action('instance.stop',id=s7_instance['id']);action('instance.remove',id=s7_instance['id']);action('uninstall',id=s7_pkg['id'])
            print('PASS S7 generated package, schema/config, real COTP/setup/S7 polling, typed write acknowledgement/readback and lifecycle',flush=True)
        finally:peer.close()
        # Pure C UA services through real HTTP, package install and storage.
        # Test-only application identities; all endpoints are private loopback.
        def ua_identity(name,uri):
            cert=home/(name+'.crt');private=home/(name+'.pem')
            # Explicit extensions avoid OpenSSL 1.1.1 appending -addext to a
            # distribution default v3_ca section and creating duplicate OIDs.
            config=home/(name+'.cnf')
            config.write_text('[req]\ndistinguished_name=dn\nx509_extensions=ua\nprompt=no\n[dn]\nCN='+name+'\n[ua]\nbasicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature,nonRepudiation,keyEncipherment,dataEncipherment\nextendedKeyUsage=serverAuth,clientAuth\nsubjectAltName=URI:'+uri+',IP:127.0.0.1\n')
            subprocess.run(['openssl','req','-x509','-newkey','rsa:2048','-nodes','-sha256','-days','1','-config',str(config),
                '-keyout',str(private),'-out',str(cert)],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,check=True,timeout=30)
            return cert.read_text(),private.read_text()
        server_cert,server_key=ua_identity('ua-server','urn:gateway:api:server')
        client_cert,client_key=ua_identity('ua-client','urn:gateway:api:client')
        ua_task=action('task.create',requestId='ua-server-task',goal='Provide encrypted OPC UA nodes',protocol='opcua-server')
        ua_draft=action('native.prepare',taskId=ua_task['id'],definition={})['nativeDraft']
        assert ua_draft['protocol']=='opcua-server' and ua_draft['id'].startswith('ua-server-')
        assert {t['name'] for t in ua_draft['tools']}=={'read_status','opcua_set_values'}
        ua_package=action('native.save',definition=ua_draft,taskId=ua_task['id'])
        ua_port=port();ua_cfg=dict(endpointUrl='opc.tcp://127.0.0.1:%d/gateway'%ua_port,listenAddress='127.0.0.1',maxConnections=8,
            allowedClients=['127.0.0.1/32'],securityMode='SignAndEncrypt',securityPolicy='Aes256_Sha256_RsaPss',certificate=server_cert,privateKey=server_key,
            namespaceUri='urn:gateway:api:data',trustedPeers=[dict(certificate=client_cert,allowWrite=True)],
            mappings=[dict(key='value',name='Local value',type='float64',source='local',initial=21.5,writable=True)])
        action('native.prepare',expected=400,taskId=ua_task['id'],definition={},config=ua_cfg)
        assert 'PRIVATE KEY' not in json.dumps(action('task.get',id=ua_task['id']))
        ua_service=action('instance.save',plugin=ua_package['id'],name='Fixture UA Server',enabled=False,config=ua_cfg)
        assert ua_service['config']['privateKeySet'] and 'privateKey' not in ua_service['config']
        public_ua=ua_service['config'];trial_cfg={**public_ua,'mappings':public_ua['mappings']+[
            dict(key='external',name='Unconnected source',type='float64',source='instance',sourceInstance='not-running-source',sourceKey='value',maxAgeMs=1000,writable=False)]}
        trial=action('native.trial',definition=ua_draft,config=trial_cfg,instanceId=ua_service['id'])
        for _ in range(100):
            checked=action('native.trial.get',id=trial['id'])
            if checked['phase']!='running':break
            time.sleep(.03)
        assert checked['phase']=='trial_success' and checked['data']['state']=='configuration_verified',checked
        with socket.socket() as sock:sock.bind(('127.0.0.1',ua_port))
        action('native.trial.stop',id=trial['id'])
        action('instance.save',id=ua_service['id'],plugin=ua_package['id'],name='Fixture UA Server',enabled=True,config=public_ua)
        for _ in range(100):
            checked=action('call',id=ua_service['id'],tool='read_status',arguments={})
            if checked.get('state')=='listening':break
            time.sleep(.03)
        assert checked['state']=='listening' and checked['securityMode']=='SignAndEncrypt',checked
        print('PASS UA Server generated package, secret refusal/redaction/retention, no-bind validation including unavailable sources and secure listener',flush=True)
        ua_client_task=action('task.create',requestId='ua-client-task',goal='Acquire an encrypted UA node',protocol='opcua-client')
        ua_point=dict(key='value',name='Remote value',nodeId='ns=2;s=value',type='float64',scale=1,offset=0,arrayIndex=-1,writable=True)
        ua_client_draft=action('native.prepare',taskId=ua_client_task['id'],definition=dict(points=[ua_point]))['nativeDraft']
        assert ua_client_draft['id'].startswith('ua-client-') and {t['name'] for t in ua_client_draft['tools']}=={'read_status','opcua_write','opcua_browse'}
        ua_client_package=action('native.save',definition=ua_client_draft,taskId=ua_client_task['id'])
        client_cfg=dict(endpointUrl=ua_cfg['endpointUrl'],securityMode='SignAndEncrypt',securityPolicy='Aes256_Sha256_RsaPss',certificate=client_cert,privateKey=client_key,
            peerCertificate=server_cert,namespaceUri=ua_cfg['namespaceUri'],intervalMs=100,timeoutMs=10000,subscribe=True)
        ua_device=action('instance.save',plugin=ua_client_package['id'],name='Fixture UA Client',enabled=True,config=client_cfg)
        assert ua_device['config']['privateKeySet'] and 'PRIVATE KEY' not in json.dumps(action('list'))
        for _ in range(300):
            checked=action('call',id=ua_device['id'],tool='read_status',arguments={})
            if checked.get('ok'):break
            time.sleep(.03)
        assert checked['channels'][0]['value']==21.5 and checked['channels'][0]['quality']=='good',checked
        action('call',id=ua_device['id'],tool='opcua_write',arguments={'values':[{'key':'value','value':42.25}]})
        for _ in range(200):
            checked=action('call',id=ua_device['id'],tool='read_status',arguments={})
            if checked.get('lastWrite',{}).get('delivery')=='server_acknowledged' and checked['channels'][0]['value']==42.25:break
            time.sleep(.03)
        assert checked['lastWrite']['delivery']=='server_acknowledged' and checked['channels'][0]['value']==42.25,checked
        action('call',id=ua_device['id'],tool='opcua_browse',arguments={'nodeId':'ns=2;s=Gateway'})
        for _ in range(100):
            checked=action('call',id=ua_device['id'],tool='read_status',arguments={})
            if checked.get('browse',{}).get('pending') is False:break
            time.sleep(.03)
        assert checked['browse']['nodes'][0]['nodeId']=='ns=2;s=value',checked
        action('call',expected=400,id=ua_device['id'],tool='opcua_write',arguments={'values':[{'key':'unknown','value':1}]})
        action('instance.save',expected=400,id=ua_device['id'],plugin=ua_client_package['id'],name='Bad policy',enabled=False,config={**ua_device['config'],'securityPolicy':'None'})
        for instance,package in [(ua_device,ua_client_package),(ua_service,ua_package)]:
            action('instance.stop',id=instance['id']);action('instance.remove',id=instance['id']);action('uninstall',id=package['id'])
        assert (runtime/'state.json').stat().st_mode&0o777==0o600
        print('PASS UA Client HTTP/package/config, encrypted acquisition/write/readback/Browse, invalid request/policy rejection and both role lifecycles',flush=True)
    finally:
        if process.poll() is None:process.send_signal(signal.SIGTERM)
        process.wait(timeout=20)
        errors=process.stderr.read().decode(errors='replace');process.stderr.close()
        if process.returncode:print(errors)
        assert process.returncode==0,process.returncode
