"""Real Linux native runtime against independent asyncua, loopback only.

The optional pinned SSH transport keeps both forwards on 127.0.0.1. No device
service, configuration registry, PLC or physical output is touched.
"""
import argparse,asyncio,base64,contextlib,json,logging,os,socket,sys,tempfile,textwrap,time
from pathlib import Path
from ua_test_support import credentials
from asyncua import Client,Server,ua
from asyncua.crypto.security_policies import SecurityPolicyBasic256Sha256,SecurityPolicyAes256Sha256RsaPss
from asyncua.server.user_managers import CertificateUserManager
SSH=['-o','BatchMode=yes','-o','IPQoS=none','-o','ConnectTimeout=10','-o','StrictHostKeyChecking=yes']

def cert_pem(p):return '-----BEGIN CERTIFICATE-----\n'+'\n'.join(textwrap.wrap(base64.b64encode(Path(p).read_bytes()).decode(),64))+'\n-----END CERTIFICATE-----\n'
def free_port():
    s=socket.socket();s.bind(('127.0.0.1',0));p=s.getsockname()[1];s.close();return p
class Runtime:
    async def start(self,fixture,host):
        args=['ssh',*SSH,host,fixture] if host else [fixture]
        self.proc=await asyncio.create_subprocess_exec(*args,stdin=asyncio.subprocess.PIPE,stdout=asyncio.subprocess.PIPE,stderr=asyncio.subprocess.PIPE)
        self.lock=asyncio.Lock();return self
    async def request(self,action,expected=None,**kw):
        if expected is None:expected=200 if action=='call' else 0
        async with self.lock:
            self.proc.stdin.write((json.dumps(dict(action=action,**kw))+'\n').encode());await self.proc.stdin.drain()
            line=await asyncio.wait_for(self.proc.stdout.readline(),40)
            if not line:raise AssertionError(('runtime terminated',(await self.proc.stderr.read()).decode()))
            reply=json.loads(line);assert reply['status']==expected,(action,reply);return reply['result']
    async def wait(self,id,predicate,timeout=20):
        end=time.monotonic()+timeout;last=None
        while time.monotonic()<end:
            last=await self.request('inspect',id=id)
            if predicate(last):return last
            await asyncio.sleep(.04)
        raise AssertionError(('runtime condition timed out',id,last))
    async def close(self):
        self.proc.stdin.close();await asyncio.wait_for(self.proc.wait(),30)
        stderr=(await self.proc.stderr.read()).decode();assert self.proc.returncode==0,(self.proc.returncode,stderr)
        assert 'AddressSanitizer' not in stderr and 'runtime error:' not in stderr,stderr

class Tunnel:
    def __init__(self,host,port,reverse=False):self.host=host;self.port=port;self.reverse=reverse;self.proc=None
    async def __aenter__(self):
        if self.host:
            self.proc=await asyncio.create_subprocess_exec('ssh',*SSH,'-o','ExitOnForwardFailure=yes','-N','-T','-R' if self.reverse else '-L',f'127.0.0.1:{self.port}:127.0.0.1:{self.port}',self.host,stdout=asyncio.subprocess.DEVNULL,stderr=asyncio.subprocess.PIPE)
            await asyncio.sleep(.3)
            if self.proc.returncode is not None:raise AssertionError(('forward failed',(await self.proc.stderr.read()).decode()))
        return self
    async def __aexit__(self,*unused):
        if self.proc and self.proc.returncode is None:self.proc.terminate();await asyncio.wait_for(self.proc.wait(),10)

def mappings():return [dict(key='temperature',name='Temperature',type='float64',source='local',initial=21.5,writable=True),dict(key='readonly',name='Read only',type='int32',source='local',initial=7,writable=False),dict(key='enabled',name='Enabled',type='bool',source='local',initial=0,writable=True)]
def points():return [dict(key=p['key'],name=p['name'],nodeId='ns=2;s='+p['key'],type=p['type'],writable=p['writable'],scale=1,offset=0,arrayIndex=-1) for p in mappings()]
class Changes:
    def __init__(self):self.values=asyncio.Queue()
    def datachange_notification(self,node,value,data):self.values.put_nowait(value)

async def run(args):
    rt=await Runtime().start(args.fixture,args.ssh);checks=[]
    baseline_resources=await rt.request('resources')
    async def passed(name):checks.append({'case':name,'ok':True});print('PASS '+name,flush=True)
    with tempfile.TemporaryDirectory(prefix='native-ua-') as tmp:
        server_uri='urn:gateway:test:server';client_uri='urn:gateway:test:client';namespace='urn:gateway:test:data'
        scert,skey=credentials(tmp,'server',server_uri);ccert,ckey=credentials(tmp,'client',client_uri)
        try:
            modes=[(p,c,m) for p,c in [('Basic256Sha256',SecurityPolicyBasic256Sha256),('Aes256_Sha256_RsaPss',SecurityPolicyAes256Sha256RsaPss)] for m in [ua.MessageSecurityMode.SignAndEncrypt,ua.MessageSecurityMode.Sign]]
            modes.append(('None',None,ua.MessageSecurityMode.None_))
            for policy,policy_class,mode in modes:
                port=free_port();url=f'opc.tcp://127.0.0.1:{port}/gateway'
                cfg=dict(endpointUrl=url,listenAddress='127.0.0.1',maxConnections=16,allowedClients=['127.0.0.1/32'],securityPolicy=policy,certificate=cert_pem(scert),privateKey=skey.read_text(),namespaceUri=namespace,trustedPeers=[dict(certificate=cert_pem(ccert),allowWrite=True)],mappings=mappings())
                cfg['securityMode']='None' if mode==ua.MessageSecurityMode.None_ else mode.name
                if policy_class is None:
                    for key in ['certificate','privateKey','trustedPeers']:cfg.pop(key)
                    cfg.update(applicationUri=server_uri,allowWrite=True)
                await rt.request('start',id='ua-server',plugin='ua-test',native=dict(protocol='opcua-server'),config=cfg,tools=[dict(name='read_status'),dict(name='opcua_set_values')])
                await rt.wait('ua-server',lambda s:s.get('data',{}).get('state')=='listening')
                async with Tunnel(args.ssh,port):
                    client=Client(url,timeout=20);client.application_uri=client_uri;client.secure_channel_timeout=4000
                    if policy_class:await client.set_security(policy_class,str(ccert),str(ckey),server_certificate=str(scert),mode=mode)
                    async with client:
                        node=client.get_node('ns=2;s=temperature');assert await node.read_value()==21.5
                        await node.write_value(22.25,ua.VariantType.Double);assert await node.read_value()==22.25
                        rows=(await rt.wait('ua-server',lambda s:s.get('data',{}).get('channels',[{}])[0].get('value')==22.25))['data']['channels'];assert rows[0]['quality']=='good'
                        h=Changes();sub=await client.create_subscription(100,h);handle=await sub.subscribe_data_change(node);assert await asyncio.wait_for(h.values.get(),5)==22.25
                        await rt.request('call',id='ua-server',tool='opcua_set_values',arguments=dict(values=[dict(key='temperature',value=23.75)]))
                        assert await asyncio.wait_for(h.values.get(),5)==23.75
                        await asyncio.sleep(4.2);assert await node.read_value()==23.75
                        await sub.unsubscribe(handle);await sub.delete()
                state=await rt.request('inspect',id='ua-server');assert state['data']['securityMode']==cfg['securityMode'],state
                await rt.request('stop',id='ua-server');await passed('native server '+policy+'/'+mode.name+' read/write, local update, subscription, renewal and stop')

                # Encrypted asyncua policies grant write services only to an
                # explicitly authorized role; trust this test client's certificate.
                manager=None
                if policy_class:
                    manager=CertificateUserManager();await manager.add_admin(ccert,'loopback test writer')
                port=free_port();url=f'opc.tcp://127.0.0.1:{port}/gateway';server=Server(user_manager=manager);await server.init();server.set_endpoint(url);await server.set_application_uri(server_uri)
                await server.load_certificate(str(scert));await server.load_private_key(str(skey))
                server.set_security_policy([ua.SecurityPolicyType.NoSecurity if policy_class is None else getattr(ua.SecurityPolicyType,('Basic256Sha256' if policy=='Basic256Sha256' else 'Aes256Sha256RsaPss')+'_'+mode.name)])
                ns=await server.register_namespace(namespace)
                for p in mappings():
                    value=bool(p['initial']) if p['type']=='bool' else p['initial'];variant=ua.Variant(value,{'float64':ua.VariantType.Double,'int32':ua.VariantType.Int32,'bool':ua.VariantType.Boolean}[p['type']])
                    node=await server.nodes.objects.add_variable(ua.NodeId(p['key'],ns),p['name'],variant)
                    if p['writable']:await node.set_writable()
                async with server:
                    async with Tunnel(args.ssh,port,True):
                        cfg=dict(endpointUrl=url,securityPolicy=policy,certificate=cert_pem(ccert),privateKey=ckey.read_text(),peerCertificate=cert_pem(scert),namespaceUri=namespace,intervalMs=100,timeoutMs=10000,subscribe=True)
                        cfg['securityMode']='None' if mode==ua.MessageSecurityMode.None_ else mode.name
                        if policy_class is None:
                            for key in ['certificate','privateKey','peerCertificate']:cfg.pop(key)
                            cfg['applicationUri']=client_uri
                        await rt.request('start',id='ua-client',plugin='ua-test',native=dict(protocol='opcua-client',points=points()),config=cfg,tools=[dict(name='read_status'),dict(name='opcua_write'),dict(name='opcua_browse')])
                        await rt.wait('ua-client',lambda s:s.get('data',{}).get('ok') is True)
                        for i in range(3):
                            value=26.5+i
                            await rt.request('call',id='ua-client',tool='opcua_write',arguments=dict(values=[dict(key='temperature',value=value)]))
                            await rt.wait('ua-client',lambda s:s.get('data',{}).get('lastWrite',{}).get('delivery')=='server_acknowledged' and s['data']['channels'][0]['value']==value and s['data']['channels'][0]['quality']=='good')
                        await rt.request('call',id='ua-client',tool='opcua_browse',arguments=dict(nodeId='i=85'))
                        result=await rt.wait('ua-client',lambda s:s.get('data',{}).get('browse',{}).get('pending') is False)
                        assert any(n['nodeId'].endswith('s=temperature') for n in result['data']['browse']['nodes']),result['data']['browse']
                        await rt.request('stop',id='ua-client')
                await passed('native client '+policy+'/'+mode.name+' subscriptions, repeated controlled write/readback, browse and stop')

            # None does not inherit application-certificate write privileges.
            port=free_port();url=f'opc.tcp://127.0.0.1:{port}/gateway'
            plain_cfg=dict(endpointUrl=url,listenAddress='127.0.0.1',maxConnections=4,allowedClients=['127.0.0.1/32'],securityMode='None',namespaceUri=namespace,mappings=mappings())
            await rt.request('start',id='ua-plain-readonly',plugin='ua-test',native=dict(protocol='opcua-server'),config=plain_cfg,tools=[dict(name='read_status')])
            await rt.wait('ua-plain-readonly',lambda s:s.get('data',{}).get('state')=='listening')
            async with Tunnel(args.ssh,port):
                async with Client(url,timeout=15) as client:
                    node=client.get_node('ns=2;s=temperature');assert await node.read_value()==21.5
                    try:await node.write_value(99,ua.VariantType.Double)
                    except ua.UaStatusCodeError as error:assert error.code==ua.StatusCodes.BadNotWritable
                    else:raise AssertionError('None mode implicitly gained write privileges')
            await rt.request('stop',id='ua-plain-readonly')
            invalid={**plain_cfg,'securityMode':'SignAndEncrypt','securityPolicy':'None'}
            await rt.request('validate',expected=422,id='ua-bad-mode',plugin='ua-test',native=dict(protocol='opcua-server'),config=invalid)
            await passed('certificate-free None is explicitly selected, defaults to read-only and rejects incompatible mode/policy pairs')

            port=free_port();url=f'opc.tcp://127.0.0.1:{port}/gateway'
            cfg=dict(endpointUrl=url,listenAddress='127.0.0.1',maxConnections=16,allowedClients=['127.0.0.1/32'],securityPolicy='Aes256_Sha256_RsaPss',certificate=cert_pem(scert),privateKey=skey.read_text(),namespaceUri=namespace,trustedPeers=[dict(certificate=cert_pem(ccert),allowWrite=False)],mappings=mappings())
            await rt.request('start',id='ua-limits',plugin='ua-test',native=dict(protocol='opcua-server'),config=cfg,tools=[dict(name='read_status')])
            await rt.wait('ua-limits',lambda s:s.get('data',{}).get('state')=='listening')
            async with Tunnel(args.ssh,port):
                clients=[]
                async def connect_one():
                    client=Client(url,timeout=25);client.application_uri=client_uri;client.secure_channel_timeout=600000
                    await client.set_security(SecurityPolicyAes256Sha256RsaPss,str(ccert),str(ckey),server_certificate=str(scert),mode=ua.MessageSecurityMode.SignAndEncrypt)
                    await client.connect();return client
                try:
                    for batch in range(3):
                        await asyncio.sleep(1.05);clients.extend(await asyncio.gather(*(connect_one() for _ in range(4))))
                    state=await rt.wait('ua-limits',lambda s:s.get('data',{}).get('sessions')==12);assert state['data']['connections']==12
                    values=await asyncio.gather(*(c.get_node('ns=2;s=temperature').read_value() for c in clients));assert values==[21.5]*12
                    resources=await rt.request('resources');assert resources['threads']<=baseline_resources['threads']+3,(baseline_resources,resources)
                    try:await clients[-1].get_node('ns=2;s=temperature').write_value(99,ua.VariantType.Double)
                    except ua.UaStatusCodeError as e:assert e.code==ua.StatusCodes.BadNotWritable
                    else:raise AssertionError('application read-only permission bypassed')
                    await passed('12 simultaneous encrypted server sessions share a bounded worker pool; application ACL denies writes to writable nodes')
                finally:
                    await asyncio.gather(*(c.disconnect() for c in clients),return_exceptions=True)
                await asyncio.sleep(1.05)
                unknown,unknown_key=credentials(tmp,'unknown','urn:gateway:test:unknown');intruder=Client(url,timeout=3);intruder.application_uri='urn:gateway:test:unknown'
                await intruder.set_security(SecurityPolicyAes256Sha256RsaPss,str(unknown),str(unknown_key),server_certificate=str(scert),mode=ua.MessageSecurityMode.SignAndEncrypt)
                try:await intruder.connect()
                except (Exception,):pass
                else:raise AssertionError('untrusted application accepted')
                finally:
                    with contextlib.suppress(Exception):await intruder.disconnect()
                insecure=Client(url,timeout=3)
                try:await insecure.connect()
                except (Exception,):pass
                else:raise AssertionError('None security session accepted')
                finally:
                    with contextlib.suppress(Exception):await insecure.disconnect()
                await asyncio.sleep(1.05)
                reader,writer=await asyncio.open_connection('127.0.0.1',port);writer.write(b'HELF\xff\xff\xff\xff');await writer.drain();assert await asyncio.wait_for(reader.read(),5)==b'';writer.close();await writer.wait_closed()
                reader,writer=await asyncio.open_connection('127.0.0.1',port);writer.write(b'H');await writer.drain();assert await asyncio.wait_for(reader.read(),7)==b'';writer.close();await writer.wait_closed()
                await passed('untrusted certificate, None security, oversize frame and slow partial header rejected without stopping service')
                await rt.request('stop',id='ua-limits')

                # Interrupt handshake work, then reuse the instance identity.
                for attempt in range(4):
                    await rt.request('start',id='ua-race',plugin='ua-test',native=dict(protocol='opcua-server'),config=cfg,tools=[dict(name='read_status')])
                    await rt.wait('ua-race',lambda s:s.get('data',{}).get('state')=='listening')
                    client=Client(url,timeout=3);client.application_uri=client_uri
                    await client.set_security(SecurityPolicyAes256Sha256RsaPss,str(ccert),str(ckey),server_certificate=str(scert),mode=ua.MessageSecurityMode.SignAndEncrypt)
                    task=asyncio.create_task(client.connect());await asyncio.sleep(.04);await rt.request('stop',id='ua-race');await asyncio.gather(task,return_exceptions=True)
                    with contextlib.suppress(Exception):await client.disconnect()
                await passed('stop and reconfigure during secure handshake safely discard old connection generations')
            await asyncio.sleep(.2)
            resources=await rt.request('resources');assert resources['threads']<=baseline_resources['threads']+3,(baseline_resources,resources)
            assert resources['fds']<=baseline_resources['fds']+4,(baseline_resources,resources)
            await passed('both roles share existing event owner and bounded crypto workers; stopped connections release descriptors')
        finally:await rt.close()
    result={'ok':True,'checks':checks}
    if args.json:Path(args.json).write_text(json.dumps(result,indent=2)+'\n',encoding='utf-8')
    print(json.dumps(result,indent=2))

if __name__=='__main__':
    logging.basicConfig(level=logging.ERROR);p=argparse.ArgumentParser();p.add_argument('--fixture',default=str(Path(__file__).resolve().parent/'plugin_runtime_fixture'));p.add_argument('--ssh');p.add_argument('--json');asyncio.run(run(p.parse_args()))
