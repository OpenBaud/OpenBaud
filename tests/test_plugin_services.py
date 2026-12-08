"""Agent-facing discovery -> draft -> explicit confirmation, isolated real I/O."""
import contextlib,copy,hashlib,json,socket,struct,subprocess,tempfile,time
from pathlib import Path
from test_plugin_creation import Api,Meter,port
from test_plugin_modbus_server import Client,receive,config as server_config
from test_plugin_rtu_slave import Bus
from test_plugin_modbus_write import Device

ROOT=Path(__file__).resolve().parents[1]

def main():
    with contextlib.ExitStack() as stack:
        meter=Meter();stack.callback(meter.close)
        bus=Bus();stack.callback(bus.close)
        home=Path(stack.enter_context(tempfile.TemporaryDirectory(prefix='gw-service-agent-',dir=ROOT/'.build')))
        api=Api(ROOT,home,{'COM2':bus.path});stack.callback(api.close)
        points=[dict(key=key,name=name,function=3,address=0,type='float32',byteOrder='ABCD',unit='C')
                for key,name in [('temperature','Workshop temperature'),('second','Second temperature')]]
        cfg=dict(channels={'device':dict(transport='tcp',host='127.0.0.1',port=meter.port)},unitId=1,pollInterval=10,timeoutMs=500)
        draft=api.create('modbus-tcp',dict(points=points),cfg);source=api.save(draft,cfg)
        api.action('instance.start',id=source['id']);api.wait(source,lambda d:d.get('ok') and len(d['channels'])==2)
        state=(home/'gateway/state.json').read_bytes()
        deadline=time.monotonic()+15
        while True:
            sources=api.action('variables',limit=1)
            first=api.action('variables',instanceId=source['id'],limit=1)
            if sources['sources'][0]['running'] and first['points'][0]['hasValue']:break
            assert time.monotonic()<deadline,(sources,first);time.sleep(.025)
        assert sources['sources'][0]['id']==source['id'] and sources['sources'][0]['pointCount']==2
        second=api.action('variables',instanceId=source['id'],offset=first['nextOffset'],limit=1)
        assert first['points'][0]['key']=='temperature' and first['points'][0]['name']=='Workshop temperature' and first['points'][0]['value']==25.5
        assert second['points'][0]['key']=='second' and second['nextOffset'] is None and first['total']==2
        assert (home/'gateway/state.json').read_bytes()==state
        for fields in [dict(limit=0),dict(limit=129),dict(limit=1.5),dict(offset=-1),dict(offset='0'),dict(instanceId=1)]:api.action('variables',expected=400,**fields)
        api.action('variables',instanceId='missing',expected=404)
        print('PASS paginated source discovery returns actual point keys, metadata and samples without changing registry state; invalid query bounds are rejected',flush=True)

        mapping=dict(key='temperature',name='Workshop temperature',unit='C',area='holding',address=0,type='float32',byteOrder='ABCD',writable=False,source='instance',sourceInstance=source['id'],sourceKey='temperature',maxAgeMs=30000)
        def prepare(protocol,config,request_id=None):
            task=api.action('task.create',protocol=protocol,requestId=request_id or 'agent-'+protocol,goal='Expose the existing Workshop temperature to the confirmed client')
            prepared=api.action('native.prepare',taskId=task['id'],definition=dict(name='Workshop '+protocol),config=config)
            assert prepared['nativeConfig']==config and prepared['setup']['ready'] and prepared['phase']=='review'
            assert not any(p['id']==prepared['nativeDraft']['id'] for p in api.action('list')['plugins'])
            return prepared
        def activate(task,start):
            result=api.action('task.activate',id=task['id'],revision=task['setup']['revision'],config=task['setup']['config'],start=start)
            if result['plugin'] not in api.packages:api.packages.append(result['plugin'])
            if result['setup']['instanceId'] not in api.instances:api.instances.append(result['setup']['instanceId'])
            instance=next(i for i in api.action('list')['instances'] if i['id']==result['setup']['instanceId'])
            return result,instance
        tcp=server_config();tcp['mappings']=[mapping]
        task=prepare('modbus-tcp-server',tcp)
        with socket.socket() as unused:unused.bind(('127.0.0.1',tcp['port']))
        task,server=activate(task,False)
        assert not server['enabled'];task,server=activate(task,True);api.wait(server,lambda d:d.get('state')=='listening')
        client=Client(tcp['port'])
        try:
            reads=meter.reads
            for _ in range(12):client.call(bytes.fromhex('0300000002'),b'\x03\x04'+struct.pack('>f',25.5))
            assert meter.reads==reads,'Serving cached values must not trigger extra device reads'
        finally:client.close()
        print('PASS generated Modbus service is only installed and started after confirmation, exposes actual cached samples and does not repoll the device on client reads',flush=True)

        serial=dict(path='COM2',baud=115200,parity='none',stopBits=1,rs485=False,unitId=1,mappings=[mapping])
        rtu=prepare('modbus-rtu-slave',serial);rtu,slave=activate(rtu,True);api.wait(slave,lambda d:d.get('state')=='listening')
        bus.call('0300000002','0304'+struct.pack('>f',25.5).hex())
        print('PASS conversational RTU service confirmation resolves COM2 and exposes the same collected variable over an independent PTY client',flush=True)

        ua_port=port();endpoint='opc.tcp://127.0.0.1:%d/agent'%ua_port
        ua_cfg=dict(endpointUrl=endpoint,listenAddress='127.0.0.1',maxConnections=8,allowedClients=['127.0.0.1/32'],securityMode='None',securityPolicy='None',applicationUri='urn:agent:service',namespaceUri='urn:agent:data',allowWrite=False,
                    mappings=[dict(key='temperature',name='Workshop temperature',unit='C',type='float64',source='instance',sourceInstance=source['id'],sourceKey='temperature',maxAgeMs=30000,writable=False)])
        ua=prepare('opcua-server',ua_cfg);ua,ua_server=activate(ua,True);api.wait(ua_server,lambda d:d.get('state')=='listening')
        ua_point=dict(key='temperature',name='Temperature',nodeId='ns=2;s=temperature',type='float64',arrayIndex=-1,writable=False)
        ua_client_cfg=dict(endpointUrl=endpoint,securityMode='None',securityPolicy='None',applicationUri='urn:agent:client',namespaceUri='urn:agent:data',intervalMs=100,timeoutMs=10000,subscribe=True)
        reader=api.create('opcua-client',dict(points=[ua_point]),ua_client_cfg);reader=api.save(reader,ua_client_cfg);api.action('instance.start',id=reader['id']);api.wait(reader,lambda d:d.get('ok') and d['channels'][0]['value']==25.5)
        print('PASS generated OPC UA node bindings provide actual collected values to a separate protocol client after one explicit confirmation',flush=True)

        invalid=api.action('task.create',protocol='modbus-tcp-server',requestId='invalid-binding',goal='Check source reference validation')
        invalid=api.action('task.update',id=invalid['id'],threadId='invalid-bindings-review')
        for instance,key in [('unknown','temperature'),(source['id'],'unknown'),(invalid['id'],'temperature')]:
            bad=copy.deepcopy(tcp);bad['mappings'][0].update(sourceInstance=instance,sourceKey=key)
            api.action('native.prepare',taskId=invalid['id'],definition={},config=bad,expected=400)
        assert not api.action('task.get',id=invalid['id']).get('nativeDraft')
        print('PASS generated mappings reject unknown instances, unknown keys and self references before installing or starting anything',flush=True)

        broker_cfg=dict(transportSecurity='none',listenAddress='127.0.0.1',port=port(),maxConnections=256,accounts=[dict(username='device',clientPrefix='service-',publishPrefix='workshop/',subscribePrefix='workshop/',allTopics=False)])
        broker=api.action('task.create',protocol='mqtt-broker',requestId='agent-mqtt-broker',goal='Workshop MQTT access with a private password entered only in the confirmation card')
        broker=api.action('task.update',id=broker['id'],threadId='broker-review')
        confirmation=home/'gateway/conversation-cards/plugin-setup'/(hashlib.sha256(b'broker-review').hexdigest()+'.json')
        broker=api.action('native.prepare',taskId=broker['id'],definition=dict(name='Workshop broker'),config=broker_cfg)
        assert broker['phase']=='needs_input' and broker['setup']['credentialsOnly'] and not broker['setup']['ready']
        raw=confirmation.read_text();assert 'validation-only-not-a-credential' not in raw and 'password' not in json.dumps(broker['nativeConfig'])
        api.action('task.activate',id=broker['id'],revision=broker['setup']['revision'],config=broker_cfg,start=True,expected=400)
        secret='private-confirmation-password';confirmed=copy.deepcopy(broker_cfg);confirmed['accounts'][0]['password']=secret
        api.action('native.prepare',taskId=broker['id'],definition={},config=confirmed,expected=400)
        saved=api.action('task.activate',id=broker['id'],revision=broker['setup']['revision'],config=confirmed,start=True)
        api.packages.append(saved['plugin']);api.instances.append(saved['setup']['instanceId'])
        assert saved['setup']['ready'] and saved['setup']['config']['accounts'][0]['passwordSet'] and secret not in json.dumps(saved)
        assert secret not in confirmation.read_text()
        service=next(i for i in api.action('list')['instances'] if i['id']==saved['setup']['instanceId']);api.wait(service,lambda d:d.get('state')=='listening')
        def utf8(value):data=value.encode();return struct.pack('>H',len(data))+data
        payload=b'\x00\x04MQTT\x04\xc2\x00\x0a'+utf8('service-fixture')+utf8('device')+utf8(secret)
        with socket.create_connection(('127.0.0.1',broker_cfg['port']),timeout=3) as peer:
            peer.sendall(b'\x10'+bytes([len(payload)])+payload);assert receive(peer,4)==b'\x20\x02\x00\x00'
        assert secret not in json.dumps(api.action('variables'))
        print('PASS Broker stages all non-secret settings, requests only missing passwords, forbids secrets in drafts and authenticates a real MQTT client after confirmation',flush=True)

        api.action('instance.stop',id=source['id']);client=Client(tcp['port'])
        try:client.call(bytes.fromhex('0300000002'),b'\x83\x04')
        finally:client.close()
        deadline=time.monotonic()+3
        while any(p.get('hasValue') for p in api.action('variables',instanceId=source['id'])['points']):
            assert time.monotonic()<deadline;time.sleep(.025)
        before=meter.reads;api.action('variables',instanceId=source['id']);assert meter.reads==before
        print('PASS stopped sources are marked unavailable and produce protocol errors; discovery never restarts or polls them',flush=True)

        api.process.terminate();api.process.wait(timeout=25)
        api.process=subprocess.Popen([str(ROOT/'tests/httpd_fixture'),str(api.port)],env=api.env,stdout=subprocess.DEVNULL,stderr=api.errors)
        for _ in range(120):
            try:catalog=api.action('list');break
            except OSError:time.sleep(.025)
        else:raise AssertionError('Restart did not become ready')
        assert any(i['id']==server['id'] and i['config']['mappings'][0]['sourceInstance']==source['id'] for i in catalog['instances'])
        assert api.action('variables',instanceId=source['id'])['total']==2
        restored=api.action('task.get',id=broker['id']);assert restored['setup']['ready'] and secret not in json.dumps(restored)
        print('PASS generated source bindings, private credential ownership and variable discovery survive a process restart',flush=True)

        retired=api.action('task.create',protocol='modbus-tcp',requestId='retired-source',goal='Keep configuration after uninstall without offering it as a new source')
        retired=api.action('native.prepare',taskId=retired['id'],definition=dict(id='retired-source-test',name='Retired collector',points=points),config=cfg)
        retired=api.action('task.activate',id=retired['id'],revision=retired['setup']['revision'],config=cfg,start=False)
        retired_id=retired['setup']['instanceId'];api.instances.append(retired_id);api.packages.append(retired['plugin'])
        assert any(s['id']==retired_id for s in api.action('variables',limit=128)['sources'])
        assert retired['plugin']!=source['plugin']
        api.action('uninstall',id=retired['plugin']);api.packages.remove(retired['plugin']);catalog=api.action('list')
        assert any(i['id']==retired_id and not i['enabled'] for i in catalog['instances'])
        assert not next(p for p in catalog['plugins'] if p['id']==retired['plugin'])['installed']
        state=(home/'gateway/state.json').read_bytes()
        assert all(s['id']!=retired_id for s in api.action('variables',limit=128)['sources'])
        assert '来源插件未安装或已卸载' in api.action('variables',instanceId=retired_id,expected=404)['error']
        bad=copy.deepcopy(tcp);bad['mappings'][0]['sourceInstance']=retired_id
        assert '来源插件未安装或已卸载' in api.action('native.prepare',taskId=invalid['id'],definition={},config=bad,expected=400)['error']
        assert (home/'gateway/state.json').read_bytes()==state
        api.process.terminate();api.process.wait(timeout=25)
        api.process=subprocess.Popen([str(ROOT/'tests/httpd_fixture'),str(api.port)],env=api.env,stdout=subprocess.DEVNULL,stderr=api.errors)
        for _ in range(120):
            try:catalog=api.action('list');break
            except OSError:time.sleep(.025)
        else:raise AssertionError('Restart did not become ready')
        assert any(i['id']==retired_id for i in catalog['instances']) and all(s['id']!=retired_id for s in api.action('variables',limit=128)['sources'])
        api.action('variables',instanceId=retired_id,expected=404)
        print('PASS uninstall retains historical device configuration but removes it from paginated discovery, direct lookup and new generated bindings, including after restart without changing query state',flush=True)

        device=Device();stack.callback(device.close)
        writer_points=[dict(key='command',name='Command',function=3,address=0,type='uint16',byteOrder='AB',writable=True),dict(key='readonly',name='Read only',function=3,address=4,type='uint16',byteOrder='AB',writable=False)]
        writer_cfg=device.config();writer_draft=api.create('modbus-tcp',dict(points=writer_points),writer_cfg,request_id='audit-modbus-writer');writer=api.save(writer_draft,writer_cfg)
        api.action('instance.start',id=writer['id']);api.wait(writer,lambda d:d.get('ok'))
        discovered=api.action('variables',instanceId=writer['id'])['points'];assert {p['key']:p['writable'] for p in discovered}==dict(command=True,readonly=False)
        config=server_config();config['mappings']=[dict(key='command',name='Command',area='holding',address=10,type='uint16',byteOrder='AB',source='instance',sourceInstance=writer['id'],sourceKey='command',maxAgeMs=5000,writable=True)]
        wtask=prepare('modbus-tcp-server',config,'agent-write-service');wtask,wserver=activate(wtask,True);api.wait(wserver,lambda d:d.get('state')=='listening')
        client=Client(config['port'])
        try:client.call(bytes.fromhex('06000a0063'),bytes.fromhex('06000a0063'))
        finally:client.close()
        api.wait(writer,lambda d:d.get('channels',[{}])[0].get('value')==99 and d['channels'][0]['quality']=='good')
        assert device.writes[-1]==bytes.fromhex('0600000063')
        bad=copy.deepcopy(config);bad['mappings'][0]['sourceKey']='readonly'
        assert '来源点位未开放设备写权限' in api.action('native.prepare',taskId=invalid['id'],definition={},config=bad,expected=400)['error']
        assert not any(p['writable'] for p in api.action('variables',instanceId=source['id'])['points'])
        print('PASS actual created source plugin advertises explicit write capability; confirmed service routes and acknowledges device writes while readonly sources cannot be enabled in a generated draft',flush=True)

if __name__=='__main__':main()
