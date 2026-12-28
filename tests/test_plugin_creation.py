#!/usr/bin/env python3
"""Create/install/run all catalog protocols through the real HTTP plugin API.

Uses an isolated HOME and registry, loopback peers and allow-listed PTYs only.
Values and write acknowledgements are checked; a running flag is insufficient.
"""
import argparse,base64,contextlib,json,os,pty,select,signal,socket,struct
import subprocess,tempfile,threading,time,urllib.error,urllib.request
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from test_plugin_modbus_server import Client as ModbusClient,mapping,config as server_config
from test_plugin_rtu_slave import Bus,crc,frame
from test_plugin_mc import PLC as McPeer,point as mc_point,config as mc_config
from test_plugin_s7 import PLC as S7Peer,point as s7_point,config as s7_config
from test_mqtt_broker import Client as MqttClient
from test_plugin_dialin import Dtu
from test_plugin_dlt645 import Meter as DltMeter, config as dlt_config, ENERGY, VOLTAGE, reply as dlt_reply

ROOT=Path(__file__).resolve().parents[1]
PROTOCOLS={'modbus-rtu','modbus-tcp','modbus-dialin','mqtt-client','http-client','mqtt-broker','modbus-tcp-server',
           'modbus-rtu-slave','melsec-mc','siemens-s7','opcua-client','opcua-server','local-io','dlt645-2007'}

def port():
    with socket.socket() as s:s.bind(('127.0.0.1',0));return s.getsockname()[1]

class Meter:
    """Small independent FC03 peer, replying with a known IEEE754 float."""
    def __init__(self,serial=False,values=(25.5,)):
        self.values=values
        self.serial=serial;self.stop=threading.Event();self.errors=[];self.reads=0
        if serial:
            self.master,self.slave=pty.openpty();self.path=os.ttyname(self.slave)
        else:
            self.socket=socket.socket();self.socket.bind(('127.0.0.1',0))
            self.port=self.socket.getsockname()[1];self.socket.listen();self.socket.settimeout(.1)
        self.thread=threading.Thread(target=self.run);self.thread.start()
    def run(self):
        try:
            if self.serial:
                buffered=b''
                while not self.stop.is_set():
                    if not select.select([self.master],[],[],.05)[0]:continue
                    buffered+=os.read(self.master,512)
                    while len(buffered)>=8:
                        q,buffered=buffered[:8],buffered[8:]
                        assert q[:6]==bytes.fromhex('010300000002') and crc(q[:6])==int.from_bytes(q[6:],'little'),q.hex()
                        data=b'\x01\x03\x04'+struct.pack('>f',25.5)
                        os.write(self.master,data+struct.pack('<H',crc(data)));self.reads+=1
            else:
                while not self.stop.is_set():
                    try:peer,_=self.socket.accept()
                    except socket.timeout:continue
                    with peer:
                        peer.settimeout(.1);buffered=b''
                        while not self.stop.is_set():
                            try:part=peer.recv(512)
                            except socket.timeout:continue
                            if not part:break
                            buffered+=part
                            while len(buffered)>=12:
                                q,buffered=buffered[:12],buffered[12:]
                                registers=int.from_bytes(q[10:12],'big')
                                assert q[2:10]==bytes.fromhex('0000000601030000') and registers in range(2,2*len(self.values)+1,2),q.hex()
                                values=self.values[:registers//2]
                                data=bytes((1,3,2*registers))+struct.pack('>'+len(values)*'f',*values)
                                reply=q[:2]+b'\0\0'+struct.pack('>H',len(data))+data
                                peer.sendall(reply[:4]);time.sleep(.002);peer.sendall(reply[4:]);self.reads+=1
        except (OSError,ConnectionError):
            if not self.stop.is_set():self.errors.append('unexpected IO error')
        except BaseException as e:self.errors.append(repr(e))
    def close(self):
        self.stop.set();self.thread.join(timeout=3);assert not self.thread.is_alive()
        if self.serial:os.close(self.master);os.close(self.slave)
        else:self.socket.close()
        assert not self.errors,self.errors

class Api:
    def __init__(self,root,home,ports,fixture=None):
        self.root=root;self.home=home;self.port=port();self.packages=[];self.instances=[];self.checks=[]
        self.setup_ids={}
        (home/'.codex').mkdir();(home/'device-type').write_text('audit')
        (home/'device-config').write_text(json.dumps({'audit':{'file-map':ports}}))
        self.env=dict(os.environ,HOME=str(home),CODEX_HOME=str(home/'.codex'),GW_PLUGIN_USER_HOME=str(home),
            GW_PLUGIN_HOME=str(home/'gateway'),GW_DEVICE_CONFIG=str(home/'device-config'),
            GW_DEVICE_TYPE=str(home/'device-type'),GW_PLUGIN_SERIAL_PORTS=':'.join(ports.values()),
            GW_GPIO_DEBUG=str(home/'gpio-debug'),GW_GPIO_ROOT=str(home/'gpio'),
            GW_UPLOAD_DIR=str(home/'uploads'),GW_TOKEN='isolated-creation-test',GW_PLUGIN_SDK=str(root/'sdk'),
            GW_PLUGIN_URL='http://127.0.0.1:%d/api/plugins'%self.port)
        self.errors=tempfile.TemporaryFile(mode='w+t')
        self.process=subprocess.Popen([str(fixture or root/'tests/httpd_fixture'),str(self.port)],env=self.env,stdout=subprocess.DEVNULL,stderr=self.errors)
        for _ in range(120):
            try:self.catalog=self.action('list');break
            except OSError:time.sleep(.05)
        else:raise AssertionError('HTTP fixture did not start')
        assert {p['id'] for p in self.catalog['protocols']}==PROTOCOLS
    def action(self,action,expected=200,**kw):
        req=urllib.request.Request('http://127.0.0.1:%d/api/plugins'%self.port,
            data=json.dumps(dict(action=action,**kw)).encode(),
            headers={'Content-Type':'application/json','X-GW-Setup':'1','X-GW-Token':'isolated-creation-test'})
        try:
            with urllib.request.urlopen(req,timeout=30) as r:code,data=r.status,json.load(r)
        except urllib.error.HTTPError as e:code,data=e.code,json.load(e)
        assert code==expected,(action,code,data);return data
    def create(self,protocol,definition=None,config=None,request_id=None):
        task=self.action('task.create',requestId=request_id or 'audit-'+protocol,goal='Verify isolated '+protocol+' plugin creation',protocol=protocol)
        args=dict(taskId=task['id'],definition=definition or {})
        if config is not None:args['config']=config
        draft=self.action('native.prepare',**args)['nativeDraft']
        assert draft['protocol']==protocol and draft['runtime']=='native'
        assert self.action('native.prepare',**args)['nativeDraft']['id']==draft['id']
        assert self.action('native.validate',definition=draft)==dict(configurationValid=True,physicalVerified=False)
        package=self.action('native.save',definition=draft,taskId=task['id']);self.packages.append(package['id'])
        installed=Path(package['directory'])
        assert not (installed/'module.wasm').exists()
        assert json.loads((installed/'gateway-plugin.json').read_text())==draft
        assert json.loads((installed/'.codex-plugin/plugin.json').read_text())['name']==draft['id']
        assert self.action('task.get',id=task['id'])['phase']=='installed'
        self.setup_ids[draft['id']]=task['id']
        return draft
    def save(self,draft,config):
        task=self.action('task.get',id=self.setup_ids[draft['id']])
        saved=self.action('task.activate',id=task['id'],revision=task['setup']['revision'],name='Isolated '+draft['protocol'],start=False,config=config)
        i=next(i for i in self.action('list')['instances'] if i['id']==saved['setup']['instanceId'])
        self.instances.append(i['id']);assert not i['enabled'];return i
    def status(self,i):return self.action('call',id=i['id'],tool='read_status',arguments={})
    def wait(self,i,predicate,timeout=20):
        end=time.monotonic()+timeout;last={}
        while time.monotonic()<end:
            last=self.status(i)
            if predicate(last):return last
            time.sleep(.025)
        raise AssertionError(('no expected runtime data',i['id'],last))
    def trial(self,draft,config,expected_value=None,expected_phase='trial_success',expected_error=None,**options):
        started=self.action('native.trial',definition=draft,config=config,**options)
        end=time.monotonic()+20
        while time.monotonic()<end:
            state=self.action('native.trial.get',id=started['id'])
            if state['phase']!='running':break
            time.sleep(.025)
        assert state['phase']==expected_phase,state
        if expected_error is not None:assert state['error']==expected_error,state
        if expected_value is not None:assert state['data']['channels'][0]['value']==expected_value,state
        self.action('native.trial.stop',id=started['id'])
        return state['data']
    def passed(self,protocol,**evidence):
        self.checks.append(dict(protocol=protocol,ok=True,**evidence));print('PASS created plugin '+protocol+': '+json.dumps(evidence),flush=True)
    def close(self):
        try:
            for ident in reversed(self.instances):self.action('instance.stop',id=ident);self.action('instance.remove',id=ident)
            for ident in reversed(self.packages):self.action('uninstall',id=ident)
            state=self.action('list')
            assert not state['instances'] and not any(p.get('installed') for p in state['plugins'])
        finally:
            self.process.send_signal(signal.SIGTERM);self.process.wait(timeout=25)
            self.errors.seek(0);errors=self.errors.read();self.errors.close()
            assert self.process.returncode==0,errors
            assert 'AddressSanitizer' not in errors and 'runtime error:' not in errors,errors

def check_local_io(api,home):
    debug=home/'gpio-debug'
    model=home/'device-type'
    model.write_text('M150UB\n')
    debug.write_text(' gpio-18  (                    |di2                 ) in  lo\n'
                     ' gpio-19  (                    |di1                 ) in  hi\n')
    outputs=[]
    for pin,initial in [(15,'0'),(20,'1')]:
        gpio=home/'gpio'/('gpio%d'%pin)
        gpio.mkdir(parents=True)
        (gpio/'direction').write_text('out\n')
        (gpio/'active_low').write_text('0\n')
        outputs.append(gpio/'value')
        outputs[-1].write_text(initial+'\n')
    stamps=lambda:[p.stat().st_mtime_ns for p in outputs]
    before=stamps()
    cfg={'pollInterval':.1}
    draft=api.create('local-io',config=cfg)
    assert [(p['key'],p['writable']) for p in draft['points']]==[('DI1',False),('DI2',False),('DO1',True),('DO2',True)]
    forged=json.loads(json.dumps(draft));forged['points'][0]['writable']=True
    api.action('native.validate',definition=forged,expected=400)
    api.action('native.trial',definition=draft,config={'gpio':15},expected=400)
    data=api.trial(draft,cfg)
    assert [p['value'] for p in data['channels']]==[True,False,False,True]
    device=api.save(draft,cfg)
    api.action('instance.start',id=device['id'])
    api.wait(device,lambda d:d.get('ok'))
    def write(values,expected=200):
        return api.action('call',id=device['id'],tool='local_io_write',arguments={'values':values},expected=expected)
    for values in [[{'key':'DI1','value':1}],[{'key':'DI2','value':0}],[{'key':'DO1','value':2}],
                   [{'key':'DO3','value':1}],[{'key':'DO1'}],[{'key':'DO1','value':1},{'key':'DI1','value':0}]]:
        write(values,400)
    assert before==stamps()
    # A live local-io writer must not take over a temporary Settings pulse.
    def pulse():
        req=urllib.request.Request('http://127.0.0.1:%d/api/settings/hardware/do'%api.port,
            data=b'{"port":"DO1","expected":false}',
            headers={'Content-Type':'application/json','X-GW-Setup':'1','X-GW-Token':api.env['GW_TOKEN']})
        with urllib.request.urlopen(req,timeout=5) as r:return json.load(r)
    with ThreadPoolExecutor(1) as pool:
        job=pool.submit(pulse)
        during=api.wait(device,lambda d:d['channels'][2].get('checking'),timeout=1.5)
        assert during['ok'] and during['channels'][2]['value'] is None and during['channels'][2]['quality']=='uncertain'
        trial=api.trial(draft,cfg,expected_phase='failed',expected_error='正在点检，请稍后试读')
        assert not trial['ok'] and trial['channels'][2]['checking']
        assert all(during['channels'][k]['quality']=='good' for k in (0,1,3))
        write([{'key':'DO1','value':0}],409)
        assert outputs[0].read_text().strip()=='1'
        assert job.result()['status']=='ok' and outputs[0].read_text().strip()=='0'
        api.wait(device,lambda d:d['channels'][2]['value'] is False and d['channels'][2]['quality']=='good')
        assert stamps()[1]==before[1]
        # Simulate a readable pin that is still high after the attempted restore.
        job=pool.submit(pulse)
        api.wait(device,lambda d:d['channels'][2].get('checking'),timeout=1.5)
        replacement=home/'stuck'
        replacement.write_text('1\n')
        replacement.replace(outputs[0])
        assert job.result()['status']=='restore_failed'
        after=api.wait(device,lambda d:d['channels'][2].get('restoreFailed'))
        assert not after['ok'] and all(after['channels'][i]['quality']=='good' for i in (0,1,3))
        trial=api.trial(draft,cfg,expected_phase='failed',expected_error='输出恢复未确认')
        assert trial['channels'][2]['restoreFailed'] and trial['channels'][2]['value'] is None
        outputs[0].write_text('0\n')
        assert api.trial(draft,cfg)['ok']
    print('PASS local I/O protects the selected DO and distinguishes active checks from unconfirmed restore')
    for index,key,value in [(0,'DO1',1),(1,'DO2',0),(0,'DO1',0)]:
        receipt=write([{'key':key,'value':value}])
        assert receipt['delivery']=='output_verified' and int(receipt['value'])==value
        data=api.status(device)
        assert data['lastWrite']['requestId']==receipt['requestId']
        assert data['channels'][index+2]['value']==bool(value) and outputs[index].read_text().strip()==str(value)
    before=stamps()
    write([{'key':'DO1','value':0}])
    debug.write_text(' gpio-18  (                    |other               ) in  hi\n')
    partial=api.wait(device,lambda d:d.get('ok') is False)
    assert [p['value'] for p in partial['channels']]==[None,None,False,False]
    model.write_text('other\n')
    assert all(p['value'] is None for p in api.wait(device,lambda d:all(p['quality']=='bad' for p in d.get('channels',[{}])))['channels'])
    write([{'key':'DO1','value':1}],409)
    api.action('instance.stop',id=device['id'])
    assert before==stamps()
    api.passed('local-io',fixedPermissions=True,noStartupWrite=True,outputReadback=True,partialReadFailure=True)

def main():
    parser=argparse.ArgumentParser();parser.add_argument('--root',type=Path,default=ROOT);parser.add_argument('--json',type=Path);args=parser.parse_args()
    root=args.root.resolve();checks=[]
    with contextlib.ExitStack() as stack:
        tcp,rtu=Meter(),Meter(serial=True);stack.callback(tcp.close);stack.callback(rtu.close)
        bus=Bus();stack.callback(bus.close)
        meter=DltMeter();stack.callback(meter.close)
        mc,s7=McPeer(),S7Peer();stack.callback(mc.close);stack.callback(s7.close)
        home=Path(stack.enter_context(tempfile.TemporaryDirectory(prefix='gw-create-all-',dir=root/'.build')))
        api=Api(root,home,{'COM1':rtu.path,'COM2':bus.path,'COM3':meter.path});stack.callback(api.close)
        point=dict(key='temperature',name='Temperature',function=3,address=0,type='float32',byteOrder='ABCD')
        for protocol,channel in [('modbus-tcp',dict(transport='tcp',host='127.0.0.1',port=tcp.port)),
                                 ('modbus-rtu',dict(transport='serial',path='COM1',baud=9600,dataBits=8,parity='none',stopBits=1))]:
            cfg=dict(channels={'device':channel},unitId=1,pollInterval=.1,timeoutMs=500)
            draft=api.create(protocol,dict(points=[point]),cfg);i=api.save(draft,cfg)
            api.trial(draft,cfg,25.5);api.action('instance.start',id=i['id'])
            data=api.wait(i,lambda d:d.get('ok') and d['channels'][0]['value']==25.5)
            assert data['protocol']==protocol
            api.passed(protocol,value=25.5,trial=True,wireReads=tcp.reads if protocol=='modbus-tcp' else rtu.reads)
            api.action('instance.stop',id=i['id'])
        catalog=next(p for p in api.catalog['protocols'] if p['id']=='dlt645-2007')
        assert catalog['connection']=='serial'
        specs=catalog['configSchema']['properties']
        serial=specs['channels']['properties']['device']['properties']
        assert serial['baud']['default']==2400 and serial['parity']['default']=='even' and 'unitId' not in specs
        cfg=dlt_config('COM3')
        draft=api.create('dlt645-2007',dict(points=[ENERGY,VOLTAGE]),cfg)
        assert draft['id'].startswith('dlt645-') and draft['name']=='DL/T 645-2007'
        assert [p['unit'] for p in draft['points']]==['kWh','V']
        assert [t['name'] for t in draft['tools']]==['read_status']
        api.action('native.validate',definition=dict(draft,points=[dict(ENERGY,writable=True)]),expected=400)
        def respond():
            meter.expect('00010000');meter.send(dlt_reply('00010000','12345678'))
            meter.expect('02010100');meter.send(dlt_reply('02010100','2215'))
        trial=api.action('native.trial',definition=draft,config=cfg)
        respond()
        for _ in range(120):
            state=api.action('native.trial.get',id=trial['id'])
            if state['phase']!='running':break
            time.sleep(.025)
        assert state['phase']=='trial_success' and not state['connectedChannels'],state
        api.action('native.trial.stop',id=trial['id'])
        meter.reset()
        i=api.save(draft,cfg)
        api.action('instance.start',id=i['id']);respond()
        data=api.wait(i,lambda d:d.get('ok'))
        assert [p['value'] for p in data['channels']]==[123456.78,221.5]
        assert data['meterAddress']==cfg['meterAddress']
        api.passed('dlt645-2007',readOnly=True,trial=True,energy=123456.78,voltage=221.5)
        api.action('instance.stop',id=i['id'])
        # Modbus RTU over TCP (docs/94): the device dials in with its registration packet, is polled and written.
        dial_port=port();cfg=dict(channels={'device':dict(transport='dialin',port=dial_port,registration='AUDIT-01')},unitId=1,pollInterval=.2,timeoutMs=500)
        draft=api.create('modbus-dialin',dict(points=[dict(key='value',name='Value',function=3,address=0,type='int16',scale=0.1,writable=True)]),cfg);i=api.save(draft,cfg)
        api.action('instance.start',id=i['id']);dtu=Dtu(dial_port,b'AUDIT-01',{1:dict(hr={0:255},coils={})});stack.callback(setattr,dtu,'stop',True)
        api.wait(i,lambda d:d.get('ok') and d['channels'][0]['value']==25.5)
        api.action('call',id=i['id'],tool='modbus_write',arguments=dict(values=[dict(key='value',value=30)]))
        api.wait(i,lambda d:d.get('lastWrite',{}).get('delivery')=='plc_acknowledged' and d['channels'][0]['value']==30)
        assert any(f[1]==6 for f in dtu.requests);api.passed('modbus-dialin',value=25.5,registered=True,writeReadback=30)
        api.action('instance.stop',id=i['id'])

        draft=api.create('modbus-tcp-server');cfg=server_config();i=api.save(draft,cfg)
        checked=api.trial(draft,cfg);assert checked['state']=='configuration_verified'
        with socket.socket() as s:s.bind(('127.0.0.1',cfg['port']))
        api.action('instance.start',id=i['id']);api.wait(i,lambda d:d.get('state')=='listening')
        client=ModbusClient(cfg['port'])
        try:
            client.call(bytes.fromhex('0300000001'),bytes.fromhex('0302000b'))
            api.action('call',id=i['id'],tool='set_values',arguments={'values':[{'key':'value','value':21}]})
            client.call(bytes.fromhex('0300000001'),bytes.fromhex('03020015'))
        finally:client.close()
        api.passed('modbus-tcp-server',initial=11,updated=21,noBindTrial=True)

        draft=api.create('modbus-rtu-slave')
        cfg=dict(path='COM2',baud=115200,parity='none',stopBits=1,rs485=False,unitId=1,mappings=[mapping()])
        i=api.save(draft,cfg);checked=api.trial(draft,cfg);assert checked['state']=='configuration_verified';bus.quiet()
        api.action('instance.start',id=i['id']);api.wait(i,lambda d:d.get('state')=='listening')
        bus.call('0300000001','0302000b')
        api.action('call',id=i['id'],tool='set_values',arguments={'values':[{'key':'value','value':22}]})
        bus.call('0300000001','03020016');api.passed('modbus-rtu-slave',initial=11,updated=22,noOpenTrial=True)

        mc.words(100,12);s7.put(0,b'\x00\x0c')
        for protocol,peer,p,cfg,tool in [('melsec-mc',mc,mc_point(),mc_config(mc.port),'mc_write'),
                                       ('siemens-s7',s7,s7_point(),s7_config(s7.port),'s7_write')]:
            draft=api.create(protocol,dict(points=[p]),cfg);i=api.save(draft,cfg);api.trial(draft,cfg,12)
            assert not peer.writes(),'trial sent a write'
            api.action('instance.start',id=i['id']);api.wait(i,lambda d:d.get('ok') and d['channels'][0]['value']==12)
            accepted=api.action('call',id=i['id'],tool=tool,arguments={'values':[{'key':'value','value':123}]})
            assert accepted['accepted'] and accepted['delivery']=='queued'
            api.wait(i,lambda d:d.get('lastWrite',{}).get('delivery')=='plc_acknowledged' and d['channels'][0]['value']==123)
            api.passed(protocol,initial=12,readback=123,acknowledged=True,readOnlyTrial=True)

        draft=api.create('mqtt-broker');mqtt_port=port()
        broker_cfg=dict(transportSecurity='none',listenAddress='127.0.0.1',port=mqtt_port,maxConnections=16,
            accounts=[dict(username=user,password='test-password',clientPrefix=prefix,publishPrefix='line/',subscribePrefix='line/')
                      for user,prefix in [('test-user','device-'),('trial-user','gw-')]])
        broker=api.save(draft,broker_cfg);api.trial(draft,broker_cfg)
        with socket.socket() as s:s.bind(('127.0.0.1',mqtt_port))
        api.action('instance.start',id=broker['id']);api.wait(broker,lambda d:d.get('state')=='listening')
        class Host:pass
        host=Host();host.port=mqtt_port;host.ctx=None;host.clients=[]
        wire=MqttClient(host,'device-audit');stack.callback(wire.close);wire.subscribe(('line/output',1))
        definition=dict(subscriptions=[dict(key='rx',name='Receive',topic='line/input',qos=1)],
                        publications=[dict(key='tx',name='Send',topic='line/output',qos=1)],
                        points=[dict(key='reading',name='Reading',subscription='rx',path='')])
        client_cfg=dict(transportSecurity='none',channels={'device':dict(transport='tcp',host='127.0.0.1',port=mqtt_port)},
            clientId='device-created',username='test-user',password='test-password',keepAlive=10,timeoutMs=5000,reconnectMinMs=200,reconnectMaxMs=1000,staleAfter=1)
        draft=api.create('mqtt-client',definition,{k:v for k,v in client_cfg.items() if k!='password'})
        mqtt=api.save(draft,client_cfg)
        # Trials intentionally use a temporary gw-* ClientId. A Broker account
        # bound to device-* must reject it even when normal operation is valid.
        refused=api.trial(draft,client_cfg,expected_phase='trial_failed')
        assert refused['state']=='failed' and refused['clientId'].startswith('gw-')
        api.trial(draft,{**client_cfg,'username':'trial-user'})
        api.action('instance.start',id=mqtt['id']);api.wait(mqtt,lambda d:d.get('ok'))
        wire.publish('line/input',b'created-plugin',qos=2)
        api.wait(mqtt,lambda d:d.get('message',{}).get('payload')==base64.b64encode(b'created-plugin').decode())
        api.action('call',id=mqtt['id'],tool='mqtt_publish',arguments=dict(key='tx',payload='created-publish',encoding='utf8'))
        wire.message('line/output',b'created-publish',qos=1)
        api.wait(mqtt,lambda d:d.get('lastPublish',{}).get('acknowledged'))
        wire.publish('line/input',b'23',qos=1)
        api.wait(mqtt,lambda d:d.get('channels') and d['channels'][0]['quality']=='good')
        stale=api.wait(mqtt,lambda d:d['channels'][0]['quality']=='stale')
        assert stale['mqttConnected'] and stale['channels'][0]['value']==23
        wire.publish('line/input',b'24',qos=1)
        api.wait(mqtt,lambda d:d['channels'][0]['quality']=='good' and d['channels'][0]['value']==24)
        api.passed('mqtt-client',received='created-plugin',published='created-publish',acknowledged=True,trialClientIdAclChecked=True,plaintextStaleAndRecovery=True)
        api.passed('mqtt-broker',independentWireClient=True,incomingQos=2,outgoingQos=1,noBindTrial=True)
        wire.close()

        ua_port=port();endpoint='opc.tcp://127.0.0.1:%d/audit'%ua_port
        server_cfg=dict(endpointUrl=endpoint,listenAddress='127.0.0.1',maxConnections=8,allowedClients=['127.0.0.1/32'],
            securityMode='None',securityPolicy='None',applicationUri='urn:audit:server',namespaceUri='urn:audit:data',allowWrite=True,
            mappings=[dict(key='value',name='Value',type='float64',source='local',initial=21.5,writable=True)])
        draft=api.create('opcua-server');server=api.save(draft,server_cfg);api.trial(draft,server_cfg)
        with socket.socket() as s:s.bind(('127.0.0.1',ua_port))
        api.action('instance.start',id=server['id']);api.wait(server,lambda d:d.get('state')=='listening')
        ua_point=dict(key='value',name='Value',nodeId='ns=2;s=value',type='float64',arrayIndex=-1,writable=True)
        cfg=dict(endpointUrl=endpoint,securityMode='None',securityPolicy='None',applicationUri='urn:audit:client',
            namespaceUri='urn:audit:data',intervalMs=100,timeoutMs=10000,subscribe=True)
        draft=api.create('opcua-client',dict(points=[ua_point]),cfg);client=api.save(draft,cfg);api.trial(draft,cfg,21.5)
        api.action('instance.start',id=client['id']);api.wait(client,lambda d:d.get('ok') and d['channels'][0]['value']==21.5)
        api.action('call',id=client['id'],tool='opcua_write',arguments={'values':[dict(key='value',value=42.25)]})
        api.wait(client,lambda d:d.get('lastWrite',{}).get('delivery')=='server_acknowledged' and d['channels'][0]['value']==42.25)
        api.action('call',id=client['id'],tool='opcua_browse',arguments=dict(nodeId='ns=2;s=Gateway'))
        api.wait(client,lambda d:d.get('browse',{}).get('pending') is False and any(n['nodeId']=='ns=2;s=value' for n in d['browse']['nodes']))
        api.action('call',id=server['id'],tool='opcua_set_values',arguments={'values':[dict(key='value',value=84.5)]})
        api.wait(client,lambda d:d.get('ok') and d['channels'][0]['value']==84.5)
        api.passed('opcua-client',initial=21.5,writeReadback=42.25,subscriptionUpdate=84.5,browse=True)
        api.passed('opcua-server',initial=21.5,writeReadback=42.25,localUpdate=84.5,noBindTrial=True)
        check_local_io(api,home)
        from test_plugin_http_api import check_http
        check_http(api,home)
        checks=api.checks
        assert {c['protocol'] for c in checks}==PROTOCOLS
    report=dict(ok=True,protocolCount=len(checks),checks=checks,cleanup=True,physicalDeviceTested=False)
    if args.json:args.json.write_text(json.dumps(report,indent=2)+'\n')

if __name__=='__main__':main()
