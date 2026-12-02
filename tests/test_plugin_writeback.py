"""Real service -> typed route -> native device writes. Loopback and allow-listed PTYs only."""
import argparse,asyncio,copy,json,os,socket,struct,threading,time
from pathlib import Path
from test_plugin_modbus_server import Runtime,Client,config,mapping,port
from test_plugin_modbus_write import Device,point,start,ready
from test_plugin_rtu_slave import Bus,frame

ROOT=Path(__file__).resolve().parents[1]

def source_map(key,address,source='collector',source_key='word',**changes):
    return dict(mapping(key,address=address),source='instance',sourceInstance=source,sourceKey=source_key,maxAgeMs=5000,**changes)

def service(rt,id,cfg,protocol='modbus-tcp-server'):
    rt.request('start',id=id,plugin='bridge-test',version='1',native=dict(protocol=protocol),config=cfg,tools=[dict(name='read_status')])
    rt.ready(id)

def first_value_near(state,expected):
    value=state.get('data',{}).get('channels',[{}])[0].get('value')
    return isinstance(value,(int,float)) and abs(value-expected)<1e-12

def main():
    parser=argparse.ArgumentParser();parser.add_argument('--fixture',type=Path,default=ROOT/'tests/plugin_runtime_fixture');args=parser.parse_args();fixture=args.fixture.resolve()
    results=[]
    def passed(s):results.append(s);print('PASS '+s,flush=True)
    for serial in (False,True):
        device=Device(serial);other=Device();bus=Bus();old=os.environ.get('GW_PLUGIN_SERIAL_PORTS')
        os.environ['GW_PLUGIN_SERIAL_PORTS']=':'.join(p for p in (device.path,bus.path) if p)
        rt=Runtime(fixture);clients=[];new_device=None
        try:
            points=[point('word'),point('second',address=1),point('wide',address=2,type='float32'),dict(point('ro',address=4),writable=False),point('scaled',address=5,type='int16',scale=.1,offset=2)]
            start(rt,device,points,timeoutMs=1500);start(rt,other,[point('word')],id='other');ready(rt);ready(rt,'other')
            cfg=config();cfg['mappings']=[mapping('local'),source_map('remote',1),source_map('second',2,source_key='second'),source_map('wide',3,source_key='wide',type='float32',byteOrder='ABCD'),source_map('ro',5,source_key='ro'),source_map('cross_a',6),source_map('cross_b',7,source='other'),source_map('alias_a',8),source_map('alias_b',9)]
            service(rt,'service',cfg);client=Client(cfg['port']);clients.append(client)
            client.call(bytes.fromhex('0600010035'),bytes.fromhex('0600010035'));ready(rt)
            assert device.writes[-1]==bytes.fromhex('1000000001020035' if serial else '0600000035')
            client.call(bytes.fromhex('1000010004080036003740200000'),bytes.fromhex('1000010004'));ready(rt)
            assert device.writes[-1]==bytes.fromhex('1000000004080036003740200000')
            client.call(bytes.fromhex('0300010004'),bytes.fromhex('03080036003740200000'))
            passed(('RTU' if serial else 'TCP')+' source receives translated addresses, complete float32/batch writes and actual reads from TCP service')
            scaled_cfg=config();scaled_cfg['mappings']=[source_map('scaled',0,source_key='scaled',type='float32',byteOrder='ABCD')];service(rt,'scaled',scaled_cfg)
            scaled=Client(scaled_cfg['port']);clients.append(scaled);scaled.call(bytes.fromhex('100000000204')+struct.pack('>f',.7),bytes.fromhex('1000000002'));ready(rt);assert device.writes[-1]==bytes.fromhex('100005000102fff3' if serial else '060005fff3')
            before=len(device.writes);scaled.call(bytes.fromhex('100000000204')+struct.pack('>f',.75),bytes.fromhex('9003'));assert len(device.writes)==before
            passed(('RTU' if serial else 'TCP')+' Float32 service values preserve documented integer scaling while actual fractional raw values are rejected')
            before=len(device.writes);other_before=len(other.writes)
            for request,response in [('0600050001','8602'),('0600030001','8603'),('10000000020400010002','9002'),('10000600020400010002','9002'),('10000800020400010002','9003')]:client.call(bytes.fromhex(request),bytes.fromhex(response))
            client.call(bytes.fromhex('0300000001'),bytes.fromhex('0302000b'))
            assert len(device.writes)==before and len(other.writes)==other_before
            passed(('RTU' if serial else 'TCP')+' source permission, partial types, mixed local/source, cross-device and duplicate target batches reject before any effect')
            reader=Client(cfg['port']);clients.append(reader);device.write_gate=threading.Event();device.mode='delay'
            client.socket.sendall(client.frame(bytes.fromhex('0600010042')));client.socket.settimeout(.1)
            try:client.socket.recv(1);raise AssertionError('service acknowledged before device')
            except socket.timeout:pass
            reader.call(bytes.fromhex('0300000001'),bytes.fromhex('0302000b'))
            reader.call(bytes.fromhex('0600010043'),bytes.fromhex('8606'))
            device.write_gate.set();client.socket.settimeout(3);assert client.response(client.transaction)==bytes.fromhex('0600010042');ready(rt)
            passed(('RTU' if serial else 'TCP')+' success waits for actual device ACK while other peers keep reading and concurrent writes report busy')
            for mode,response in [('reject','8602'),('busy','8606'),('drop','860b'),('mismatch','860b')]:
                ready(rt);before=len(device.writes);device.mode=mode
                client.call(bytes.fromhex('0600010044'),bytes.fromhex(response));ready(rt);time.sleep(.15);assert len(device.writes)==before+1
                receipt=rt.request('call',id='service',tool='read_status')['lastWrite']
                assert receipt['exceptionCode']==bytes.fromhex(response)[1],receipt
            passed(('RTU' if serial else 'TCP')+' rejected/lost/malformed device ACKs propagate exceptions and are never replayed')
            ready(rt);device.write_gate=threading.Event();device.mode='delay';before=len(device.writes)
            abandoned=Client(cfg['port']);abandoned.socket.sendall(abandoned.frame(bytes.fromhex('0600010045')))
            deadline=time.monotonic()+2
            while len(device.writes)==before and time.monotonic()<deadline:time.sleep(.005)
            assert len(device.writes)==before+1;abandoned.close()
            replacement=Client(cfg['port']);clients.append(replacement);replacement.call(bytes.fromhex('0300000001'),bytes.fromhex('0302000b'))
            device.write_gate.set();ready(rt);time.sleep(.1);replacement.socket.settimeout(.1)
            try:replacement.socket.recv(1);raise AssertionError('old reply delivered to replacement peer')
            except socket.timeout:pass
            replacement.socket.settimeout(3)
            passed(('RTU' if serial else 'TCP')+' closed upstream connections cannot redirect a late completion to a reused peer')
            slave_cfg=dict(path=bus.path,baud=115200,parity='none',stopBits=1,rs485=False,unitId=1,mappings=[mapping('local'),source_map('remote',10)])
            service(rt,'slave',slave_cfg,'modbus-rtu-slave');bus.call('06000a0046','06000a0046');ready(rt);assert device.writes[-1]==bytes.fromhex('1000000001020046' if serial else '0600000046')
            device.mode='busy'
            bus.call('06000a0047','8606')
            receipt=rt.request('call',id='slave',tool='read_status')['lastWrite']
            assert receipt['delivery']=='device_rejected' and receipt['exceptionCode']==6,receipt
            ready(rt)
            before=len(device.writes)
            device.write_gate=threading.Event()
            device.mode='delay'
            try:
                bus.send(frame('06000a0047',0))
                deadline=time.monotonic()+1
                while len(device.writes)==before and time.monotonic()<deadline:time.sleep(.005)
                assert len(device.writes)==before+1
                bus.call('0300000001','0302000b')
            finally:
                device.write_gate.set()
            rt.wait('slave',lambda s:s.get('data',{}).get('lastWrite',{}).get('delivery')=='device_acknowledged')
            bus.quiet(.1)
            ready(rt)
            assert len(device.writes)==before+1
            bus.call('03000a0001','03020047')
            passed(('RTU' if serial else 'TCP')+' source preserves busy exceptions and permits local RTU reads while a silent broadcast awaits its ACK')
            ready(rt);device.write_gate=threading.Event();device.mode='delay';before=len(device.writes)
            client.socket.sendall(client.frame(bytes.fromhex('0600010049')))
            deadline=time.monotonic()+2
            while len(device.writes)==before and time.monotonic()<deadline:time.sleep(.005)
            assert len(device.writes)==before+1
            new_device=Device();start(rt,new_device,points);assert client.response(client.transaction)==bytes.fromhex('860b')
            device.write_gate.set();ready(rt);assert not new_device.writes
            passed(('RTU' if serial else 'TCP')+' reconfiguring the source with the same ID cannot acknowledge or replay an earlier generation write')
            rt.request('stop',id='collector');client.call(bytes.fromhex('0600010048'),bytes.fromhex('860a'))
            passed(('RTU' if serial else 'TCP')+' stopped source fails the gateway path without mutating cached values')
        finally:
            for client in clients:client.close()
            rt.close();device.close();other.close();bus.close()
            if new_device:new_device.close()
            if old is None:os.environ.pop('GW_PLUGIN_SERIAL_PORTS',None)
            else:os.environ['GW_PLUGIN_SERIAL_PORTS']=old

    route_limit=96
    devices=[Device() for _ in range(route_limit+1)];rt=Runtime(fixture);clients=[]
    try:
        for i,device in enumerate(devices):
            rt.request('start',id='device_%d'%i,plugin='bounded-route',version='1',native=dict(protocol='modbus-tcp',points=[point('word')]),config=device.config(timeoutMs=5000),tools=[dict(name='read_status')]);ready(rt,'device_%d'%i)
            device.write_gate=threading.Event();device.mode='delay'
        cfg=config();cfg['maxConnections']=route_limit+1
        cfg['mappings']=[source_map('command_%d'%i,i,source='device_%d'%i) for i in range(route_limit+1)];service(rt,'bounded',cfg)
        for i in range(route_limit):
            client=Client(cfg['port']);clients.append(client);client.socket.sendall(client.frame(struct.pack('>BHH',6,i,100+i)))
        deadline=time.monotonic()+3
        while sum(len(d.writes) for d in devices)<route_limit and time.monotonic()<deadline:time.sleep(.005)
        assert sum(len(d.writes) for d in devices)==route_limit
        extra=Client(cfg['port']);clients.append(extra)
        extra.call(struct.pack('>BHH',6,route_limit,100+route_limit),bytes.fromhex('8606'));assert not devices[route_limit].writes
        for device in devices:device.write_gate.set()
        for i,client in enumerate(clients[:route_limit]):assert client.response(client.transaction)==struct.pack('>BHH',6,i,100+i)
        passed(f'{route_limit} pending routes reject excess work before device IO and accepted requests complete without extra runtime threads')
        assert rt.request('resources')['threads']==2
    finally:
        for client in clients:client.close()
        rt.close()
        for device in devices:device.close()

    from test_plugin_mc import PLC as McPLC,point as mc_point,config as mc_config
    from test_plugin_s7 import PLC as S7PLC,point as s7_point,config as s7_config
    for protocol,oracle,define,connect in [('melsec-mc',McPLC,mc_point,mc_config),('siemens-s7',S7PLC,s7_point,s7_config)]:
        plc=oracle();rt=Runtime(fixture);client=None;scaled=None
        try:
            rt.request('start',id='collector',plugin='route-test',version='1',native=dict(protocol=protocol,points=[define()]),config=connect(plc.port),tools=[dict(name='read_status')])
            ready(rt);cfg=config();cfg['mappings']=[source_map('command',0,source_key='value')];service(rt,'service',cfg)
            client=Client(cfg['port']);client.call(bytes.fromhex('060000005d'),bytes.fromhex('060000005d'))
            state=rt.wait('collector',lambda s:s.get('data',{}).get('channels',[{}])[0].get('value')==93 and s['data']['channels'][0]['quality']=='good')
            assert state['data']['lastWrite']['delivery']=='plc_acknowledged'
            plc.write_mode='item' if protocol=='siemens-s7' else 'end'
            client.call(bytes.fromhex('060000005e'),bytes.fromhex('8604'))
            plc.write_mode=''
            passed(protocol+' source reuses its explicit native writer and returns a correlated device acknowledgement')
            rt.request('start',id='collector',plugin='route-test',version='2',native=dict(protocol=protocol,points=[define(type='int16',scale=.1,offset=2)]),config=connect(plc.port),tools=[dict(name='read_status')]);ready(rt)
            cfg=config();cfg['mappings']=[source_map('scaled',0,source_key='value',type='float32',byteOrder='ABCD')];service(rt,'scaled',cfg);scaled=Client(cfg['port']);scaled.call(bytes.fromhex('100000000204')+struct.pack('>f',.7),bytes.fromhex('1000000002'));rt.wait('collector',lambda s:first_value_near(s,.7))
            passed(protocol+' Float32 mapped engineering values round only within their wire representation error')
        finally:
            if client:client.close()
            if scaled:scaled.close()
            rt.close();plc.close()

    async def ua_test():
        from asyncua import Client as UaClient,ua
        async def await_value(node,expected):
            end=time.monotonic()+3
            while time.monotonic()<end:
                value=await node.read_data_value(raise_on_bad_status=False)
                if value.StatusCode.is_good() and value.Value.Value==expected:return
                await asyncio.sleep(.02)
            raise AssertionError(('no good UA readback',expected,value))
        device=Device();rt=Runtime(fixture)
        try:
            start(rt,device,[point('word'),dict(point('ro',address=1),writable=False),point('scaled',address=5,type='int16',scale=.1,offset=2)]);ready(rt)
            endpoint='opc.tcp://127.0.0.1:%d/writeback'%port()
            cfg=dict(endpointUrl=endpoint,listenAddress='127.0.0.1',maxConnections=8,allowedClients=['127.0.0.1/32'],securityMode='None',securityPolicy='None',applicationUri='urn:gateway:writeback',namespaceUri='urn:gateway:writeback:values',allowWrite=True,
                mappings=[dict(key='value',name='Value',type='uint16',writable=True,source='instance',sourceInstance='collector',sourceKey='word',maxAgeMs=5000),dict(key='blocked',name='Blocked',type='uint16',writable=True,source='instance',sourceInstance='collector',sourceKey='ro',maxAgeMs=5000),dict(key='scaled',name='Scaled',type='float32',writable=True,source='instance',sourceInstance='collector',sourceKey='scaled',maxAgeMs=5000)])
            service(rt,'ua',cfg,'opcua-server')
            async with UaClient(endpoint,timeout=4) as client:
                node=client.get_node('ns=2;s=value');blocked=client.get_node('ns=2;s=blocked')
                device.write_gate=threading.Event();device.mode='delay'
                pending=asyncio.create_task(node.write_value(ua.Variant(75,ua.VariantType.UInt16)))
                await asyncio.sleep(.12);assert not pending.done(),'UA response preceded device ACK'
                device.write_gate.set();await pending
                await await_value(node,75)
                scaled_node=client.get_node('ns=2;s=scaled');await scaled_node.write_value(ua.Variant(.7,ua.VariantType.Float));await await_value(scaled_node,struct.unpack('>f',struct.pack('>f',.7))[0]);assert device.writes[-1]==bytes.fromhex('060005fff3')
                before=len(device.writes)
                try:await blocked.write_value(ua.Variant(76,ua.VariantType.UInt16));raise AssertionError('readonly source accepted')
                except ua.UaStatusCodeError:pass
                assert len(device.writes)==before
                device.mode='drop'
                try:await node.write_value(ua.Variant(77,ua.VariantType.UInt16));raise AssertionError('lost ACK reported success')
                except ua.UaStatusCodeError:pass
                await asyncio.sleep(.25);assert len(device.writes)==before+1
            passed('independent OPC UA client waits for device ACK, reads actual values and receives permission/timeout errors')
            cfg=copy.deepcopy(cfg);cfg['allowWrite']=False;cfg['endpointUrl']='opc.tcp://127.0.0.1:%d/readonly'%port()
            service(rt,'ua-ro',cfg,'opcua-server');before=len(device.writes)
            async with UaClient(cfg['endpointUrl'],timeout=4) as client:
                try:await client.get_node('ns=2;s=value').write_value(ua.Variant(78,ua.VariantType.UInt16));raise AssertionError('application ACL bypassed')
                except ua.UaStatusCodeError:pass
            assert len(device.writes)==before
            passed('OPC UA application and source/node write permissions must all be open')
            from asyncua import Server
            server=Server();await server.init();url='opc.tcp://127.0.0.1:%d/device'%port();server.set_endpoint(url)
            uri='urn:gateway:independent:source';ns=await server.register_namespace(uri)
            remote=await server.nodes.objects.add_variable(ua.NodeId('value',ns),'Value',ua.Variant(12,ua.VariantType.UInt16));await remote.set_writable()
            remote_scaled=await server.nodes.objects.add_variable(ua.NodeId('scaled',ns),'Scaled',ua.Variant(0,ua.VariantType.Int16));await remote_scaled.set_writable()
            async with server:
                definition=dict(protocol='opcua-client',points=[dict(key='value',name='Value',nodeId='ns=%d;s=value'%ns,type='uint16',scale=1,offset=0,arrayIndex=-1,writable=True),dict(key='scaled',name='Scaled',nodeId='ns=%d;s=scaled'%ns,type='int16',scale=.1,offset=2,arrayIndex=-1,writable=True)])
                connection=dict(endpointUrl=url,securityMode='None',securityPolicy='None',applicationUri='urn:gateway:route-client',namespaceUri=uri,intervalMs=100,timeoutMs=2000,subscribe=False)
                rt.request('start',id='ua-source',plugin='ua-source-test',version='1',native=definition,config=connection,tools=[dict(name='read_status')])
                loop=asyncio.get_running_loop();await loop.run_in_executor(None,lambda:ready(rt,'ua-source'))
                config2=config();config2['mappings']=[source_map('command',0,source='ua-source',source_key='value')];service(rt,'ua-route',config2)
                wire=Client(config2['port'])
                try:
                    await loop.run_in_executor(None,lambda:wire.call(bytes.fromhex('060000005e'),bytes.fromhex('060000005e')))
                    assert await remote.read_value()==94
                    await loop.run_in_executor(None,lambda:rt.wait('ua-source',lambda s:s.get('data',{}).get('channels',[{}])[0].get('value')==94))
                finally:wire.close()
                config3=config();config3['mappings']=[source_map('scaled',0,source='ua-source',source_key='scaled',type='float32',byteOrder='ABCD')];service(rt,'ua-scaled',config3);wire=Client(config3['port'])
                try:
                    await loop.run_in_executor(None,lambda:wire.call(bytes.fromhex('100000000204')+struct.pack('>f',.7),bytes.fromhex('1000000002')))
                    assert await remote_scaled.read_value()==-13
                finally:wire.close()
            passed('OPC UA Client source routes to an independent server and supplies real subsequent readback')
        finally:rt.close();device.close()
    asyncio.run(ua_test())
    print(json.dumps(dict(ok=True,groups=len(results))),flush=True)

if __name__=='__main__':main()
