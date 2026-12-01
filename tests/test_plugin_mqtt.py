#!/usr/bin/env python3
"""Native host integration with an independent TLS/MQTT loopback wire peer."""
import argparse
import base64
import json
import os
import re
import shutil
import pathlib
import socket
import ssl
import struct
import subprocess
import tempfile
import threading
import time
from test_secure_mqtt import create_ca, issue, packet, mqtt_string, read_packet, string_at

ROOT=pathlib.Path(__file__).resolve().parents[1]
PAYLOAD=bytes(range(256))*48+b'\x00\xff'

class Peer:
    def __init__(self,cert,key,subscriptions=1,drop=False,refuse=False,deny=False,family=socket.AF_INET,will=None,messages=None,device=None,port=0):
        self.messages=messages   # [(topic, payload, seconds to wait first)] sent after the last SUBACK, QoS 0
        self.device=device       # device(topic, payload) -> [(topic, payload)] answered to each client PUBLISH, QoS 0
        self.context=ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.context.minimum_version=self.context.maximum_version=ssl.TLSVersion.TLSv1_2
        self.context.set_ciphers('ECDHE-RSA-AES128-GCM-SHA256');self.context.set_ecdh_curve('prime256v1')
        self.context.load_cert_chain(cert,key)
        self.socket=socket.socket(family,socket.SOCK_STREAM);self.socket.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1)   # port: the same broker back again
        self.socket.bind(('::1' if family==socket.AF_INET6 else '127.0.0.1',port));self.socket.listen();self.socket.settimeout(.2)
        self.port=self.socket.getsockname()[1];self.subscriptions=subscriptions;self.drop=drop;self.refuse=refuse;self.deny=deny
        self.client_ids=[];self.publishes=[];self.subscribed=0;self.pubacks=0;self.pings=0;self.graceful=0;self.errors=[];self.will=will;self.wills=[]
        self.stop=threading.Event();self.active=None;self.thread=threading.Thread(target=self.run,daemon=True);self.thread.start()
    def run(self):
        while not self.stop.is_set():
            try:raw,_=self.socket.accept()
            except socket.timeout:continue
            except OSError:return
            stream=None
            try:
                raw.settimeout(5);self.active=raw
                stream=self.context.wrap_socket(raw,server_side=True);self.active=stream
                h,body=read_packet(stream);assert h==0x10
                protocol,offset=string_at(body,0);assert protocol==b'MQTT' and body[offset]==4
                flags=body[offset+1];assert flags&2 and bool(flags&4)==bool(self.will)
                client,offset=string_at(body,offset+4);self.client_ids.append(client.decode())
                actual=None
                if flags&4:
                    topic,offset=string_at(body,offset);payload,offset=string_at(body,offset)
                    actual=(topic,payload,(flags>>3)&3,bool(flags&32));assert actual==self.will
                self.wills.append(actual)
                if flags&0x80:
                    user,offset=string_at(body,offset);assert user==b'fixture-user'
                if flags&0x40:
                    password,offset=string_at(body,offset);assert password==b'fixture-password'
                assert offset==len(body)
                stream.sendall(packet(0x20,b'\0'+bytes([5 if self.refuse else 0])))
                if self.refuse:continue
                count=0
                while not self.stop.is_set():
                    h,body=read_packet(stream);kind=h>>4
                    if kind==8:
                        ident=body[:2];topic,offset=string_at(body,2);assert len(body)==offset+1 and body[offset] in (0,1)
                        count+=1;self.subscribed+=1
                        stream.sendall(packet(0x90,ident+bytes([128 if self.deny else body[offset]])))
                        if count==self.subscriptions and not self.deny and self.messages is not None:
                            for message in self.messages:   # an optional fourth item marks a retained message
                                topic,payload,delay=message[:3];time.sleep(delay);stream.sendall(packet(0x31 if message[3:] and message[3] else 0x30,mqtt_string(topic)+payload))
                        elif count==self.subscriptions and not self.deny:
                            outgoing=packet(0x32,mqtt_string(b'fixture/incoming')+struct.pack('!H',411)+PAYLOAD)
                            for i in range(0,len(outgoing),137):stream.sendall(outgoing[i:i+137])
                    elif kind==3:
                        topic,offset=string_at(body,0);qos=(h>>1)&3;ident=body[offset:offset+2] if qos else b'';offset+=2 if qos else 0
                        self.publishes.append((topic,body[offset:]))
                        if self.drop:self.drop=False;break
                        if qos:stream.sendall(packet(0x40,ident))
                        for answer_topic,answer,*qos1 in (self.device(topic,body[offset:]) if self.device else []):
                            header=0x30
                            if qos1:
                                packet_id,duplicate=qos1
                                header=0x3a if duplicate else 0x32
                                answer=struct.pack('!H',packet_id)+answer
                            stream.sendall(packet(header,mqtt_string(answer_topic)+answer))
                    elif kind==4:
                        assert body==struct.pack('!H',411);self.pubacks+=1
                    elif kind==12:
                        assert not body;self.pings+=1;stream.sendall(packet(0xd0))
                    elif kind==14:
                        assert not body;plain=stream.unwrap();plain.close();self.graceful+=1;break
                    else:raise AssertionError((h,body))
            except (ssl.SSLError,EOFError,OSError) as error:self.errors.append(type(error).__name__)
            except Exception as error:self.errors.append(repr(error))
            finally:
                if stream:stream.close()
                raw.close();self.active=None
    def close(self):
        self.stop.set();self.socket.close()
        if self.active:
            try:self.active.shutdown(socket.SHUT_RDWR)
            except OSError:pass
        self.thread.join(6);assert not self.thread.is_alive()

def main():
    parser=argparse.ArgumentParser();parser.add_argument('--fixture',type=pathlib.Path,default=ROOT/'tests/plugin_runtime_fixture');parser.add_argument('--json',type=pathlib.Path)
    args=parser.parse_args();results=[]
    plugin_home=tempfile.mkdtemp(prefix='native-mqtt-home-')   # northbound disk queues stay private
    process=subprocess.Popen([str(args.fixture)],stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True,env=dict(os.environ,GW_PLUGIN_HOME=plugin_home))
    def request(action,**fields):
        process.stdin.write(json.dumps(dict(action=action,**fields))+'\n');process.stdin.flush()
        line=process.stdout.readline();assert line,(action,process.poll());return json.loads(line)
    def wait(ident,condition,timeout=8):
        until=time.monotonic()+timeout;last={}
        while time.monotonic()<until:
            reply=request('inspect',id=ident);assert reply['status']==0,reply;last=reply['result']
            if condition(last):return last
            time.sleep(.025)
        raise AssertionError(last)
    def passed(name):results.append(dict(case=name,passed=True));print('PASS '+name,flush=True)
    with tempfile.TemporaryDirectory(prefix='native-mqtt-') as temporary:
        root=pathlib.Path(temporary);ca,ca_key=create_ca(root,'HostRoot');leaf,key=issue(root,'localhost',ca,ca_key,san='DNS:localhost,IP:127.0.0.1,IP:::1');other,_=create_ca(root,'OtherRoot')
        def start(ident,peer,*,count=1,host='127.0.0.1',identity='localhost',trust=ca,trial=False,overrides=None,definition=None,tools=None):
            definition=definition or {'protocol':'mqtt-client','subscriptions':[dict(key='sub'+str(i),name='Subscription '+str(i),topic='fixture/'+str(i)+'/#',qos=1) for i in range(count)],'publications':[dict(key='out',name='Outgoing',topic='fixture/outgoing',qos=1)]}
            config=dict(channels={'device':dict(transport='tcp',host=host,port=peer.port)},serverName=identity,caCertificate=trust.read_text(),keepAlive=1,timeoutMs=3000,reconnectMinMs=200,reconnectMaxMs=1000,username='fixture-user',password='fixture-password')
            config.update(overrides or {})
            return request('start',id=ident,plugin='mqtt-fixture',version='1.0.0',native=definition,config=config,trial=trial,tools=tools or [dict(name='read_status'),dict(name='mqtt_publish')])
        peers=[]
        try:
            peer=Peer(leaf,key,subscriptions=16);peers.append(peer)
            assert start('many-subscriptions',peer,count=16,host='localhost')['status']==0
            state=wait('many-subscriptions',lambda s:s.get('data',{}).get('ok') and s['data'].get('messagesReceived',0)>0)
            assert state['data']['tlsAuthenticated'] and state['data']['subscriptionsConfirmed']==16
            assert base64.b64decode(state['data']['message']['payload'])==PAYLOAD
            assert peer.subscribed==16 and 'fixture-password' not in json.dumps(state)
            binary=bytes(range(256))*32
            result=request('call',id='many-subscriptions',tool='mqtt_publish',arguments=dict(key='out',encoding='base64',payload=base64.b64encode(binary).decode()))
            assert result['status']==0 and result['result']['delivery']=='pending_puback'
            wait('many-subscriptions',lambda s:s.get('data',{}).get('lastPublish',{}).get('acknowledged'))
            assert peer.publishes[-1]==(b'fixture/outgoing',binary)
            assert request('call',id='many-subscriptions',tool='mqtt_publish',arguments=dict(key='unknown',payload='x'))['status']==400
            assert request('call',id='many-subscriptions',tool='mqtt_publish',arguments=dict(key='out',encoding='base64',payload='YR=='))['status']==400
            wait('many-subscriptions',lambda s:peer.pings>0,timeout=4)
            assert request('stop',id='many-subscriptions')['status']==0
            wait('many-subscriptions',lambda s:s.get('phase')=='stopped')
            until=time.monotonic()+2   # "stopped" can be seen before the peer thread has read the DISCONNECT
            while peer.graceful!=1 and time.monotonic()<until:time.sleep(.02)
            assert peer.graceful==1
            request('remove',id='many-subscriptions')
            passed('DNS/failover, 16 subscriptions, binary receive, 8 KiB publish/PUBACK, heartbeat and graceful stop')

            # Southbound (custom JSON): subscribed messages parsed into points by field path, with
            # scale/offset, on/off values, wildcards, a whole-message number, failures and data timeout.
            telemetry=b'{"data":{"temp":23.5,"on":true},"values":[1,"2.5"]}'
            peer=Peer(leaf,key,subscriptions=2,messages=[(b'fixture/telemetry',telemetry,0),(b'fixture/tank/value',b' 42 ',0),(b'$SYS/tank/value',b'7',0),(b'fixture/telemetry',b'not json',1.2)]);peers.append(peer)
            points=[dict(key='temp',name='Temperature',unit='C',subscription='telemetry',path='data.temp',scale=2,offset=1),
                    dict(key='on',name='Running',subscription='telemetry',path='data.on',type='bool'),
                    dict(key='second',name='Second value',subscription='telemetry',path='values[1]'),
                    dict(key='gone',name='Missing field',subscription='telemetry',path='data.missing'),
                    dict(key='level',name='Tank level',subscription='level',path='')]
            south={'protocol':'mqtt-client','subscriptions':[dict(key='telemetry',name='Telemetry',topic='fixture/telemetry',qos=0),dict(key='level',name='Level',topic='+/+/value',qos=1)],'publications':[],'points':points}
            assert start('south',peer,definition=south,overrides=dict(staleAfter=2))['status']==0
            def channel(state,key):return next(c for c in state['data']['channels'] if c['key']==key)
            state=wait('south',lambda s:s.get('data',{}).get('channels') and channel(s,'level')['quality']=='good')
            assert channel(state,'temp')['value']==48.0 and channel(state,'temp')['quality']=='good' and channel(state,'temp')['unit']=='C',channel(state,'temp')
            assert channel(state,'on')['value'] is True and channel(state,'second')['value']==2.5 and channel(state,'level')['value']==42,state['data']['channels']
            assert channel(state,'gone')['quality']=='bad' and channel(state,'gone')['status']=='消息中没有该字段' and channel(state,'gone')['value'] is None
            assert channel(state,'level')['revision']==1,'a $-topic never matches a leading wildcard'
            state=wait('south',lambda s:channel(s,'temp')['quality']=='bad',timeout=5)
            assert channel(state,'temp')['status']=='消息不是 JSON' and channel(state,'temp')['value'] is None and channel(state,'level')['value']==42
            state=wait('south',lambda s:channel(s,'level')['quality']=='stale',timeout=5)
            assert channel(state,'level')['status']=='数据过期' and channel(state,'level')['value']==42 and channel(state,'level')['ageMs']>=2000
            request('stop',id='south');wait('south',lambda s:s.get('phase')=='stopped');request('remove',id='south')
            passed('Southbound points from custom JSON: field paths, scale/offset, on/off, wildcards, whole-message numbers, parse failures and data timeout')

            # Southbound writes: a writable point publishes its template (the value converted back through scale)
            # to its topic; only the device's own report of the written value on the subscription confirms it.
            # Broker acknowledgement alone is not execution, and nothing is resent.
            device=dict(setpoint=605,run=True,mode='follow')
            def boiler(topic,payload):
                if topic!=b'fixture/boiler/set' or device['mode']=='silent':return []
                if device['mode']=='follow':device.update({k:v for k,v in json.loads(payload).items() if k in ('setpoint','run')})
                return [(b'fixture/boiler/state',json.dumps(dict(data=dict(setpoint=device['setpoint'],run=device['run']))).encode())]
            peer=Peer(leaf,key,messages=[(b'fixture/boiler/state',b'{"data":{"setpoint":605,"run":true}}',0)],device=boiler);peers.append(peer)
            writable=[dict(key='setpoint',name='Setpoint',unit='C',subscription='state',path='data.setpoint',scale=0.1,writable=True,publication='set',template='{"setpoint": ${value}}',confirmSeconds=2),
                      dict(key='run',name='Running',subscription='state',path='data.run',type='bool',writable=True,publication='set',template='{"run": ${value}, "ts": ${timestamp}}',confirmSeconds=2),
                      dict(key='shown',name='Shown only',subscription='state',path='data.setpoint')]
            boiler_definition={'protocol':'mqtt-client','subscriptions':[dict(key='state',name='State',topic='fixture/boiler/state',qos=1)],
                               'publications':[dict(key='set',name='Set',topic='fixture/boiler/set',qos=1)],'points':writable}
            assert start('writer',peer,definition=boiler_definition,tools=[dict(name='read_status'),dict(name='mqtt_publish'),dict(name='mqtt_write')])['status']==0
            near=lambda a,b:a is not None and abs(a-b)<1e-9
            last=lambda s:s['data'].get('lastWrite',{})
            def write(*values):return request('call',id='writer',tool='mqtt_write',arguments=dict(values=[dict(key=k,value=v) for k,v in values]))
            state=wait('writer',lambda s:s.get('data',{}).get('channels') and channel(s,'setpoint')['quality']=='good')
            assert near(channel(state,'setpoint')['value'],60.5) and channel(state,'setpoint')['writable'] and channel(state,'run')['writable'] and not channel(state,'shown')['writable']
            reply=write(('setpoint',62))
            assert reply['status']==0 and reply['result']['accepted'] and reply['result']['delivery']=='pending_puback',reply
            first=reply['result']['requestId']
            state=wait('writer',lambda s:last(s).get('delivery')=='device_confirmed')
            assert peer.publishes[-1]==(b'fixture/boiler/set',b'{"setpoint": 620}'),peer.publishes[-1]
            entry=last(state)['values'][0];assert last(state)['requestId']==first and entry['brokerAcknowledged'] and entry['confirmed'] and near(entry['readback'],62),last(state)
            row=channel(state,'setpoint');assert near(row['value'],62) and row['writeResult']=='device_confirmed' and row['writeValue']==62 and 'writeResult' not in channel(state,'run')
            assert write(('run',0))['status']==0   # cards and the model send on/off as 0/1
            state=wait('writer',lambda s:last(s).get('requestId')==first+1 and last(s).get('delivery')=='device_confirmed')
            command=json.loads(peer.publishes[-1][1]);assert command['run'] is False and abs(command['ts']/1000-time.time())<60,command
            assert channel(state,'run')['value'] is False
            assert channel(state,'setpoint')['writeResult']=='device_confirmed' and channel(state,'setpoint')['writeValue']==62,'each point keeps its own last write'
            assert write(('setpoint',58.5),('run',True))['status']==0   # two points, two messages, both read back
            state=wait('writer',lambda s:last(s).get('requestId')==first+2 and last(s).get('delivery')=='device_confirmed')
            assert [json.loads(p[1]).get('setpoint') for p in peer.publishes[-2:]]==[585,None] and device['run'] is True
            for bad in [(('shown',1),),(('run',2),),(('setpoint',1),('setpoint',2)),(('unknown',1),),tuple(('setpoint',i) for i in range(9))]:
                assert write(*bad)['status']==400,bad
            device['mode']='ignore'   # answers with its unchanged state
            assert write(('setpoint',70))['status']==0
            assert write(('run',0))['status']==409,'one write at a time'
            state=wait('writer',lambda s:last(s).get('delivery')=='not_confirmed',timeout=5)
            entry=last(state)['values'][0];assert entry['brokerAcknowledged'] and not entry['confirmed'] and near(entry['readback'],58.5) and '不一致' in last(state)['reason'],last(state)
            assert channel(state,'setpoint')['writeResult']=='not_confirmed' and near(channel(state,'setpoint')['value'],58.5)
            device['mode']='silent'
            assert write(('run',0))['status']==0
            state=wait('writer',lambda s:last(s).get('delivery')=='not_confirmed' and last(s)['values'][0]['key']=='run',timeout=5)
            assert last(state)['values'][0]['readback'] is None and '没有收到' in last(state)['reason'],last(state)
            device['mode']='follow';peer.drop=True   # the broker drops the connection before PUBACK
            assert write(('setpoint',61))['status']==0
            state=wait('writer',lambda s:last(s).get('delivery')=='uncertain' and last(s)['values'][0]['key']=='setpoint',timeout=5)
            assert 'Broker 尚未确认' in last(state)['reason'] and not last(state)['values'][0]['brokerAcknowledged'],last(state)
            assert sum(1 for t,_ in peer.publishes if t==b'fixture/boiler/set')==7,'nothing is resent'
            state=wait('writer',lambda s:s['data'].get('ok'),timeout=5)   # reconnected; the next write works again
            assert write(('setpoint',61))['status']==0
            wait('writer',lambda s:last(s).get('delivery')=='device_confirmed')
            def completed(target):
                reply=write(('setpoint',target))
                assert reply['status']==0,reply
                rid=reply['result']['requestId']
                state=wait('writer',lambda s:last(s).get('requestId')==rid and
                           last(s).get('delivery') in ('device_confirmed','not_confirmed','uncertain'),timeout=5)
                return last(state)

            device.update(mode='ignore',setpoint=0)
            near_zero=completed(5e-10)
            assert near_zero['delivery']=='not_confirmed' and near_zero['values'][0]['readback']==0,near_zero
            for target in (0,-5e-17):
                device['mode']='follow'
                result=completed(target)
                assert result['delivery']=='device_confirmed' and result['values'][0]['readback']==target,result
            passed('Small nonzero targets survive publication and require a matching fresh readback; zero still confirms')

            report_topic=b'fixture/boiler/state'
            reading=b'{"data":{"setpoint":620}}'
            peer.device=lambda topic,payload:[(report_topic,reading,411,False)]
            assert completed(62)['delivery']=='device_confirmed'
            peer.device=lambda topic,payload:[(report_topic,reading,411,True)]
            repeated=completed(62)
            assert repeated['delivery']=='not_confirmed' and repeated['values'][0]['readback'] is None,repeated
            peer.device=lambda topic,payload:[(report_topic,reading,411,False)]
            assert completed(62)['delivery']=='device_confirmed'
            passed('Retransmitted telemetry cannot confirm a new write; a fresh QoS 1 publication can reuse the packet ID')
            request('stop',id='writer');wait('writer',lambda s:s.get('phase')=='stopped');request('remove',id='writer')
            passed('Southbound writes: template per point, scale converted back, broker acknowledgement versus device readback, mismatch, silence, disconnect, one write at a time')

            # Northbound: another device's points as the user's own template, one message per device; on change
            # (with a deadband) and on a period; offline messages wait on disk, survive a restart and go out after
            # reconnecting, live ones first, nothing lost.
            def messages(peer,topic):return [json.loads(m) for t,m in list(peer.publishes) if t==topic]
            uplink={'protocol':'mqtt-client','subscriptions':[],'publications':[dict(key='manual',name='Manual',topic='fixture/manual',qos=1)]}
            source={'protocol':'mqtt-client','subscriptions':[dict(key='state',name='State',topic='fixture/boiler/state',qos=0)],'publications':[],
                    'points':[dict(key='temp',name='Temperature',unit='C',subscription='state',path='data.temp'),dict(key='on',name='Running',subscription='state',path='data.on',type='bool'),
                              dict(key='gone',name='Missing',subscription='state',path='data.gone')]}
            def reports(state):return state.get('data',{}).get('reports',[{}])[0]
            def spool(state):return state.get('data',{}).get('spool',{})
            change=dict(key='boiler',name='Boiler "A"',instanceId='source',points=['temp','on','gone'],topic='fixture/${gateway}/boiler',qos=1,interval=60,onChange=True,deadband=0.1,
                        template='{"dev": "${device}", "gw": "${gateway}", "ts": ${timestamp}, "at": "${time}", "v": {"temp": ${temp}, "on": ${on}, "gone": ${gone}}}')
            platform=Peer(leaf,key,subscriptions=0);peers.append(platform);boiler_topic=('fixture/%s/boiler'%socket.gethostname()).encode()
            assert start('reporter',platform,definition=uplink,overrides=dict(reports=[change],spoolMb=8))['status']==0
            state=wait('reporter',lambda s:reports(s).get('sent',0)>=1)
            assert reports(state)['error']=='设备未运行或没有有效读数，点位按 null 上报',reports(state)
            boiler=Peer(leaf,key,messages=[(b'fixture/boiler/state',b'{"data":{"temp":20,"on":true}}',0),(b'fixture/boiler/state',b'{"data":{"temp":20.05,"on":true}}',1.2),
                                           (b'fixture/boiler/state',b'{"data":{"temp":21,"on":true}}',1.2)]);peers.append(boiler)
            assert start('source',boiler,definition=source)['status']==0
            wait('reporter',lambda s:any(m['v']['temp']==21 for m in messages(platform,boiler_topic)),timeout=10)
            got=messages(platform,boiler_topic)
            assert [m['v']['temp'] for m in got]==[None,20,21],got   # 20.05 is inside the deadband
            first=got[1];assert first['v']['on'] is True and first['v']['gone'] is None and first['dev']=='Boiler "A"' and first['gw']==socket.gethostname(),first
            assert abs(first['ts']/1000-time.time())<60 and re.fullmatch(r'\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}Z',first['at']),first
            assert time.strftime('%Y-%m-%dT%H:%M:%S',time.gmtime(first['ts']//1000))==first['at'][:19]
            state=wait('reporter',lambda s:reports(s).get('result')=='broker_acknowledged')
            assert reports(state)['sent']==3 and reports(state)['cached']==0 and 'error' not in reports(state) and spool(state)['messages']==0
            request('stop',id='reporter');wait('reporter',lambda s:s.get('phase')=='stopped');request('remove',id='reporter')

            periodic=dict(key='boiler',name='Boiler',instanceId='source',points=['temp'],topic='fixture/up/periodic',qos=1,interval=1,template='{"ts": ${timestamp}, "temp": ${temp}}')
            platform=Peer(leaf,key,subscriptions=0);peers.append(platform);address=platform.port
            settings=dict(reports=[periodic],spoolMb=8)
            assert start('backfill',platform,definition=uplink,overrides=settings)['status']==0
            wait('backfill',lambda s:len(messages(platform,b'fixture/up/periodic'))>=2,timeout=6)
            platform.close();online=messages(platform,b'fixture/up/periodic')   # the platform goes away
            state=wait('backfill',lambda s:spool(s).get('messages',0)>=2 and reports(s).get('result')=='cached',timeout=8)
            request('stop',id='backfill');wait('backfill',lambda s:s.get('phase')=='stopped');request('remove',id='backfill')
            assert start('backfill',platform,definition=uplink,overrides=settings)['status']==0   # restarted while offline
            before=spool(state)['messages']
            state=wait('backfill',lambda s:spool(s).get('messages',0)>=before+2,timeout=8)
            assert spool(state)['oldestMs']<=online[-1]['ts']+2500 and spool(state)['dropped']==0,spool(state)
            assert os.path.isdir(os.path.join(plugin_home,'spool','backfill'))
            waiting=spool(state)['messages'];back=time.time()*1000
            platform=Peer(leaf,key,subscriptions=0,port=address);peers.append(platform)   # the platform is back
            state=wait('backfill',lambda s:s['data'].get('ok') and spool(s).get('messages',1)==0 and len(messages(platform,b'fixture/up/periodic'))>=waiting+1,timeout=12)
            later=messages(platform,b'fixture/up/periodic')
            assert sum(1 for m in later if m['ts']<back)>=waiting and spool(state)['resent']>=waiting,(waiting,later)
            times=sorted({m['ts'] for m in online+later})
            assert all(b-a<=2500 for a,b in zip(times,times[1:])),('gap',times)   # the outage left no hole
            assert all(m['temp']==21 for m in online+later)
            request('stop',id='backfill');wait('backfill',lambda s:s.get('phase')=='stopped');request('remove',id='backfill')
            request('stop',id='source');wait('source',lambda s:s.get('phase')=='stopped');request('remove',id='source')
            passed('Northbound reports: own template with escaped names, null for missing readings, on change with deadband, period, disk queue across outage and restart, resent with original times, no gap')

            # Platform control: commands on a control topic write only the points named in rules (through the
            # runtime's routed write), checked for range and age, one reply each with the device's final result;
            # retained commands are not run again; a device with a write open answers busy.
            plant=dict(setpoint=605,run=True)
            def plant_device(topic,payload):
                if topic!=b'fixture/boiler/set':return []
                command=json.loads(payload)
                if command.get('setpoint')==770:return []   # 77 C is never carried out
                plant.update({k:v for k,v in command.items() if k in ('setpoint','run')})
                return [(b'fixture/boiler/state',json.dumps(dict(data=dict(setpoint=plant['setpoint'],run=plant['run']))).encode())]
            field=Peer(leaf,key,messages=[(b'fixture/boiler/state',b'{"data":{"setpoint":605,"run":true}}',0)],device=plant_device);peers.append(field)
            assert start('plant-boiler',field,definition=boiler_definition,tools=[dict(name='read_status'),dict(name='mqtt_publish'),dict(name='mqtt_write')])['status']==0
            wait('plant-boiler',lambda s:s.get('data',{}).get('channels') and channel(s,'setpoint')['quality']=='good')
            host=socket.gethostname();command_topic=('fixture/%s/boiler/set'%host).encode();reply_topic=('fixture/%s/boiler/reply'%host).encode()
            reply='{"id": "${id}", "point": "${point}", "result": "${result}", "reason": "${reason}", "value": ${value}, "readback": ${readback}, "gw": "${gateway}"}'
            setpoint=dict(key='setpoint',name='Setpoint',instanceId='plant-boiler',point='setpoint',topic='fixture/${gateway}/boiler/set',qos=1,valuePath='setpoint',min=30,max=90,
                          idPath='id',timePath='ts',maxAgeSeconds=30,replyTopic='fixture/${gateway}/boiler/reply',replyQos=1,replyTemplate=reply)
            running=dict(key='run',name='Running',instanceId='plant-boiler',point='run',topic='fixture/${gateway}/boiler/set',valuePath='run',replyTopic='fixture/${gateway}/boiler/reply',replyTemplate=reply)
            now=int(time.time()*1000);cmd=lambda **f:json.dumps(f).encode()
            platform=Peer(leaf,key,subscriptions=1,messages=[(command_topic,cmd(id='c1',setpoint=62,ts=now),0),(command_topic,cmd(id='c2',setpoint=95,ts=now),.4),
                (command_topic,cmd(id='c3',setpoint=60,run=False,ts=now),.4),(command_topic,cmd(id='c4',setpoint=61,ts=now-120000),.4),
                (command_topic,cmd(id='c5',setpoint=50,ts=now),.2,True),(command_topic,cmd(id='c6',setpoint=77,ts=now),.2),(command_topic,cmd(id='c7',setpoint=63,ts=now),.3),
                (command_topic,cmd(other=1),.1)]);peers.append(platform)
            assert start('control',platform,definition=uplink,overrides=dict(controls=[setpoint,running]))['status']==0
            def replies():return [json.loads(m) for t,m in list(platform.publishes) if t==reply_topic]
            wait('control',lambda s:any(r['id']=='c6' for r in replies()),timeout=12)
            got={(r['id'],r['point']):r for r in replies()}
            assert [(r['id'],r['point'],r['result']) for r in replies()]==[('c1','setpoint','ok'),('c2','setpoint','rejected'),('c3','setpoint','ok'),('c3','run','ok'),
                                                                            ('c4','setpoint','expired'),('c7','setpoint','busy'),('c6','setpoint','uncertain')],replies()
            first=got[('c1','setpoint')];assert first['value']==62 and near(first['readback'],62) and first['gw']==host and first['reason']=='',first
            assert got[('c2','setpoint')]['reason']=='超出允许范围 30–90' and got[('c2','setpoint')]['value']==95
            assert got[('c3','run')]['value'] is False and got[('c3','run')]['readback'] is False and plant['setpoint']==600 and plant['run'] is False
            assert got[('c4','setpoint')]['reason'].startswith('命令已过期') and got[('c7','setpoint')]['reason']=='设备上一个写入还没有完成'
            assert '不确定' in got[('c6','setpoint')]['reason'] and plant['setpoint']!=500,'the retained c5 was not run'
            state=wait('control',lambda s:s['data'].get('controls',{}).get('pending')==0)
            control=state['data']['controls'];log=control['log']
            assert control['rules']==2 and control['topics']==1 and control['received']==8 and control['executed']==3 and state['data']['subscriptionCount']==1,control
            assert [e['result'] for e in log[:2]]==['uncertain','ignored'] and log[1]['reason']=='消息里没有可执行的字段',log[:2]   # newest first; c6 settles last
            assert any(e['result']=='ignored' and e['reason']=='保留消息不执行' for e in log) and all(e['replied'] for e in log if e['result']!='ignored')
            request('stop',id='control');wait('control',lambda s:s.get('phase')=='stopped');request('remove',id='control')
            request('stop',id='plant-boiler');wait('plant-boiler',lambda s:s.get('phase')=='stopped');request('remove',id='plant-boiler')
            passed('Platform control: allowed points only, value/match/range/age checks, two points of one device in turn, retained commands ignored, busy, one reply with the final result')

            peer=Peer(leaf,key,family=socket.AF_INET6);peers.append(peer);assert start('ipv6',peer,host='::1',identity='::1')['status']==0
            state=wait('ipv6',lambda s:s.get('data',{}).get('ok'));assert state['data']['tlsAuthenticated']
            request('remove',id='ipv6');passed('IPv6 transport and IPv6 certificate identity')

            peer=Peer(leaf,key,drop=True);peers.append(peer);assert start('reconnect',peer)['status']==0
            wait('reconnect',lambda s:s.get('data',{}).get('ok'))
            assert request('call',id='reconnect',tool='mqtt_publish',arguments=dict(key='out',payload='uncertain-delivery'))['status']==0
            state=wait('reconnect',lambda s:s.get('data',{}).get('ok') and s['data'].get('connectionAttempts',0)>=2)
            assert len(peer.client_ids)>=2 and peer.client_ids[0]==peer.client_ids[1]
            assert state['data']['lastPublish']['delivery']=='uncertain' and len(peer.publishes)==1
            assert peer.subscribed>=2
            request('remove',id='reconnect');passed('Reconnect keeps ClientId, restores subscriptions, marks uncertain publish without automatic replay')

            for ident,options in [('wrong-identity',dict(identity='wrong.example.test')),('untrusted-ca',dict(trust=other))]:
                peer=Peer(leaf,key);peers.append(peer);assert start(ident,peer,trial=True,**options)['status']==0
                state=wait(ident,lambda s:s.get('phase')=='trial_failed');assert not peer.client_ids and not state['data']['tlsAuthenticated']
                request('remove',id=ident);passed(ident+' fails before MQTT credentials')

            for ident,options in [('credentials-refused',dict(refuse=True)),('subscription-refused',dict(deny=True))]:
                peer=Peer(leaf,key,**options);peers.append(peer);assert start(ident,peer,trial=True)['status']==0
                state=wait(ident,lambda s:s.get('phase')=='trial_failed');assert not state['data']['ok']
                request('remove',id=ident);passed(ident+' is not reported as trial success')

            peer=Peer(leaf,key);peers.append(peer);assert start('temporary-trial',peer,trial=True,overrides={'clientId':'production-client','will':dict(enabled=True,topic='fixture/status',payload='offline',encoding='utf8',qos=1,retain=True)})['status']==0
            state=wait('temporary-trial',lambda s:s.get('phase')=='trial_success')
            assert state['data']['subscriptionsConfirmed']==1 and peer.client_ids[0]!='production-client' and not peer.publishes and peer.wills==[None] and not state['data']['willEnabled']
            request('remove',id='temporary-trial');passed('Trial validates TLS/CONNACK/SUBACK with temporary ID and no business publish')

            peer=Peer(leaf,key);peers.append(peer)
            durations=[]
            for i in range(12):
                before=time.monotonic();assert start('reused-slot',peer)['status']==0
                assert request('remove',id='reused-slot')['status']==0;durations.append(time.monotonic()-before)
            assert start('reused-slot',peer,overrides={'clientId':'final-generation'})['status']==0
            state=wait('reused-slot',lambda s:s.get('data',{}).get('ok'))
            assert state['data']['clientId']=='final-generation' and max(durations)<1.5
            request('remove',id='reused-slot');passed('Stop/reconfigure during work discards stale results and leaves owner responsive')
        finally:
            process.stdin.close();process.wait(timeout=15)
            for peer in peers:peer.close()
            shutil.rmtree(plugin_home,ignore_errors=True)
        assert process.returncode==0
    summary=dict(status='passed',groups=len(results),results=results)
    if args.json:args.json.write_text(json.dumps(summary,indent=2)+'\n',encoding='utf-8')
    print(json.dumps(dict(status='passed',groups=len(results))))

if __name__=='__main__':main()
