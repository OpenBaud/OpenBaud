"""Security mode selection through HTTP and previously saved native schemas.

Uses a private HOME/Codex registry, loopback listeners and temporary local
values. Installed package files are checked for accidental schema rewrites.
"""
import argparse,hashlib,json,os,signal,socket,subprocess,tempfile,time,urllib.error,urllib.request
from pathlib import Path
from test_secure_mqtt import create_ca

def free_port():
    with socket.socket() as sock:sock.bind(('127.0.0.1',0));return sock.getsockname()[1]

def main():
    parser=argparse.ArgumentParser();parser.add_argument('--root',type=Path,default=Path(__file__).resolve().parents[1]);parser.add_argument('--json',type=Path);args=parser.parse_args();root=args.root.resolve();checks=[]
    def passed(name):checks.append({'case':name,'ok':True});print('PASS '+name,flush=True)
    with tempfile.TemporaryDirectory(prefix='gw-mode-api-',dir=root/'.build') as temp:
        home=Path(temp);(home/'.codex').mkdir();number=free_port();runtime=home/'gateway'
        (home/'device-type').write_text('fixture');(home/'device-config').write_text(json.dumps({'fixture':{'file-map':{}}}))
        env=dict(os.environ,HOME=str(home),CODEX_HOME=str(home/'.codex'),GW_PLUGIN_USER_HOME=str(home),GW_PLUGIN_HOME=str(runtime),GW_DEVICE_CONFIG=str(home/'device-config'),GW_DEVICE_TYPE=str(home/'device-type'),GW_UPLOAD_DIR=str(home/'uploads'),GW_TOKEN='fixture-mode-token',GW_PLUGIN_SDK=str(root/'sdk'),GW_PLUGIN_URL='http://127.0.0.1:%d/api/plugins'%number)
        process=subprocess.Popen([str(root/'tests/httpd_fixture'),str(number)],env=env,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
        def action(verb,expected=200,**kw):
            req=urllib.request.Request('http://127.0.0.1:%d/api/plugins'%number,data=json.dumps(dict(action=verb,**kw)).encode(),headers={'Content-Type':'application/json','X-GW-Setup':'1','X-GW-Token':'fixture-mode-token'})
            try:
                with urllib.request.urlopen(req,timeout=30) as response:code=response.status;data=json.load(response)
            except urllib.error.HTTPError as error:code=error.code;data=json.load(error)
            assert code==expected,(verb,code,data);return data
        def wait(instance,predicate):
            until=time.monotonic()+20;last=None
            while time.monotonic()<until:
                last=next((r for r in action('list')['runtime'] if r['id']==instance['id']),{})
                if predicate(last.get('data',{})):return last['data']
                time.sleep(.03)
            raise AssertionError(('runtime condition',last))
        packages=[];instances=[];frozen=[]
        def legacy(protocol,definition=None):
            task=action('task.create',requestId='modes-'+protocol,goal='Configure explicit communication modes',protocol=protocol)
            draft=action('native.prepare',taskId=task['id'],definition=definition or {})['nativeDraft']
            schema=draft['configSchema'];schema['required']=list(set(schema.get('required',[])+(['caCertificate'] if protocol=='mqtt-client' else ['certificate'])))
            schema['properties'].pop('transportSecurity',None);schema['properties'].pop('securityMode',None)
            package=Path(task['workspace'])/'package';(package/'.codex-plugin').mkdir(parents=True)
            wire=json.dumps(draft,ensure_ascii=False).encode();(package/'gateway-plugin.json').write_bytes(wire)
            (package/'.codex-plugin/plugin.json').write_text(json.dumps({'name':draft['id'],'version':draft['version'],'description':draft['name']}))
            installed=action('install',directory=str(package));packages.append(installed)
            state=json.loads((runtime/'state.json').read_text());saved=next(p for p in state['plugins'] if p['id']==installed['id'])
            stored=Path(saved['directory'])/'gateway-plugin.json';frozen.append((stored,hashlib.sha256(stored.read_bytes()).hexdigest()))
            public=next(p for p in action('list')['plugins'] if p['id']==installed['id'])
            key='transportSecurity' if protocol.startswith('mqtt') else 'securityMode'
            assert key in public['configSchema']['properties']
            assert key not in saved['manifest']['configSchema']['properties']
            return installed
        def save(package,config,enabled=True):
            value=action('instance.save',plugin=package['id'],name='Mode fixture',enabled=enabled,config=config);instances.append(value);return value
        try:
            for _ in range(100):
                try:action('list');break
                except OSError:time.sleep(.05)
            else:raise AssertionError('HTTP fixture unavailable')
            bp=legacy('mqtt-broker');cp=legacy('mqtt-client',{'subscriptions':[{'key':'rx','name':'Receive','topic':'line/value','qos':1}],'publications':[{'key':'tx','name':'Send','topic':'line/value','qos':1}]})
            port=free_port();bc={'transportSecurity':'none','listenAddress':'127.0.0.1','port':port,'maxConnections':16,'accounts':[{'username':'test-user','password':'test-password','clientPrefix':'device-','publishPrefix':'line/','subscribePrefix':'line/'}]}
            broker=save(bp,{k:v for k,v in bc.items() if k!='transportSecurity'});assert broker['config']['transportSecurity']=='none';wait(broker,lambda data:data.get('state')=='listening')
            cc={'transportSecurity':'none','channels':{'device':{'transport':'tcp','host':'127.0.0.1','port':port}},'clientId':'device-api','username':'test-user','password':'test-password','keepAlive':10,'timeoutMs':10000,'reconnectMinMs':200,'reconnectMaxMs':1000}
            client=save(cp,cc);state=wait(client,lambda data:data.get('ok'));assert state['transportSecurity']=='none' and not state['tlsAuthenticated']
            action('call',id=client['id'],tool='mqtt_publish',arguments={'key':'tx','payload':'API mode'})
            wait(client,lambda data:data.get('message',{}).get('payload')=='QVBJIG1vZGU=' and data.get('lastPublish',{}).get('acknowledged'))
            default_client=save(cp,{k:v for k,v in cc.items() if k!='transportSecurity'},False)
            assert default_client['config']['transportSecurity']=='none'
            action('instance.save',expected=400,plugin=cp['id'],name='Missing TLS CA',enabled=False,config={**cc,'transportSecurity':'tls'})
            ca,_=create_ca(home,'default-regression-ca')
            tls_config={**cc,'transportSecurity':'tls','caCertificate':ca.read_text()}
            encrypted=save(cp,tls_config,False)
            encrypted=action('instance.save',id=encrypted['id'],plugin=cp['id'],name='Retain TLS',enabled=False,config={k:v for k,v in tls_config.items() if k!='transportSecurity'})
            assert encrypted['config']['transportSecurity']=='tls'
            passed('legacy MQTT packages expose plaintext defaults, persist new omitted modes and still require TLS credentials when TLS is selected')
            sp=legacy('opcua-server');up=legacy('opcua-client',{'points':[{'key':'value','name':'Value','nodeId':'ns=2;s=value','type':'float64','writable':False}]})
            port=free_port();url='opc.tcp://127.0.0.1:%d/gateway'%port
            sc={'securityMode':'None','endpointUrl':url,'listenAddress':'127.0.0.1','maxConnections':4,'allowedClients':['127.0.0.1/32'],'namespaceUri':'urn:gateway:mode:values','mappings':[{'key':'value','name':'Value','type':'float64','writable':False,'source':'local','initial':21.5}]}
            server=save(sp,{k:v for k,v in sc.items() if k!='securityMode'});assert server['config']['securityMode']=='None';wait(server,lambda data:data.get('state')=='listening')
            uc={'securityMode':'None','endpointUrl':url,'namespaceUri':'urn:gateway:mode:values','intervalMs':100,'timeoutMs':10000,'subscribe':True}
            ua_client=save(up,{k:v for k,v in uc.items() if k!='securityMode'});assert ua_client['config']['securityMode']=='None';state=wait(ua_client,lambda data:data.get('ok') and data.get('channels',[{}])[0].get('value')==21.5)
            assert state['securityMode']=='None' and state['securityPolicy'].endswith('#None')
            action('instance.save',expected=400,plugin=up['id'],name='Invalid combination',enabled=False,config={**uc,'securityMode':'SignAndEncrypt','securityPolicy':'None'})
            for protocol in ('mqtt-client','mqtt-broker','opcua-client','opcua-server'):
                schema=next(p['configSchema']['properties'] for p in action('list')['protocols'] if p['id']==protocol)
                key='transportSecurity' if protocol.startswith('mqtt') else 'securityMode'
                assert schema[key]['default']==('none' if protocol.startswith('mqtt') else 'None')
            action('instance.stop',id=ua_client['id'])
            edited=action('instance.save',id=ua_client['id'],plugin=up['id'],name='Preserve selected mode',enabled=False,config={k:v for k,v in uc.items() if k!='securityMode'})
            assert edited['config']['securityMode']=='None'
            passed('all four live schemas default to plaintext; omitted UA modes exchange subscribed values and existing selections survive editing')
            task=action('task.create',requestId='mode-default-prepare',goal='Prepare with the current default',protocol='opcua-client')
            prepared=action('native.prepare',taskId=task['id'],definition={'points':[{'key':'value','name':'Value','nodeId':'ns=2;s=value','type':'float64','writable':False}]},config={k:v for k,v in uc.items() if k!='securityMode'})
            assert prepared['nativeConfig']['securityMode']=='None'
            trial=action('native.trial',definition=prepared['nativeDraft'],config={k:v for k,v in uc.items() if k!='securityMode'})
            wait(trial,lambda data:data.get('ok') and data.get('securityMode')=='None')
            action('native.trial.stop',id=trial['id'])
            passed('new preparation and trial APIs use the same plaintext default without application certificates')
            assert all(hashlib.sha256(path.read_bytes()).hexdigest()==digest for path,digest in frozen)
            assert 'test-password' not in json.dumps(action('list'))
            for instance in reversed(instances):action('instance.stop',id=instance['id']);action('instance.remove',id=instance['id'])
            for package in reversed(packages):action('uninstall',id=package['id'])
            passed('all modes preserve package integrity, credential redaction and independent stop/remove/uninstall lifecycles')
        finally:
            if process.poll() is None:process.send_signal(signal.SIGTERM)
            process.wait(timeout=30);errors=process.stderr.read().decode(errors='replace')
            assert process.returncode==0,(process.returncode,errors[-2000:])
    result={'ok':True,'checks':checks}
    if args.json:args.json.write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps(result,indent=2))
if __name__=='__main__':main()
