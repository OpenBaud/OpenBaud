"""Opt-in native UA capacity/soak test; independent clients, loopback SSH only.

Requires the test-only asyncua dependency, a private review directory containing
the fixture and child.py/observe.py, and an existing read-only guard baseline.
No production plugin is created and only test-local values are written.
"""
import argparse,asyncio,collections,contextlib,datetime,hashlib,json,logging,shlex,socket,subprocess,tempfile,time,traceback
from pathlib import Path
from test_plugin_ua import Runtime,Tunnel,credentials,cert_pem,free_port,Client,ua,SSH,SecurityPolicyAes256Sha256RsaPss,SecurityPolicyBasic256Sha256
from asyncua.common import connection as ua_connection

class DeadlineClient(Client):
    """Test peer: count the 75% deadline from the authenticated token creation.

    Keep independent asyncua encoding, cryptography, token validation and the
    post-renewal ServerState Read. This avoids charging OPN/Read latency again
    before the next 75% sleep. The unmodified peer remains an explicit option.
    """
    async def open_secure_channel(self,renew=False):
        result=await super().open_secure_channel(renew)
        connection=self.uaclient.protocol._connection
        token=connection.next_security_token if connection.next_security_token.TokenId else connection.security_token
        now=ua_connection.datetime.now(datetime.timezone.utc)
        remaining=(token.CreatedAt+datetime.timedelta(milliseconds=.75*token.RevisedLifetime)-now).total_seconds()
        self.renew_deadline=time.monotonic()+remaining;self.renew_created=token.CreatedAt
        return result
    async def _renew_channel_loop(self):
        self.renewal_requests=0;self.renewal_late_ms=0;self.renewal_age_ms=0
        while not self._closing:
            deadline=self.renew_deadline
            await asyncio.sleep(max(0,deadline-time.monotonic()))
            if self._closing:return
            self.renewal_requests+=1
            self.renewal_late_ms=max(self.renewal_late_ms,(time.monotonic()-deadline)*1000)
            self.renewal_age_ms=max(self.renewal_age_ms,(ua_connection.datetime.now(datetime.timezone.utc)-self.renew_created).total_seconds()*1000)
            await self.open_secure_channel(renew=True)
            await self.nodes.server_state.read_value()

async def common_ports(args,count):
    if not args.ssh:
        ports=[]
        while len(ports)<count:
            port=free_port()
            if port not in ports:ports.append(port)
        return ports
    # The remote Broker load can occupy thousands of ephemeral source ports.
    # A port free only on the independent-client host is insufficient.
    candidates=[]
    for port in range(23000,23128):
        try:
            with socket.socket() as probe:probe.bind(('127.0.0.1',port))
            candidates.append(port)
        except OSError:pass
    code='import json,socket\nports=[]\nfor p in '+repr(candidates)+':\n try:\n  s=socket.socket();s.bind(("127.0.0.1",p));ports.append(p)\n except OSError:pass\n finally:s.close()\nprint(json.dumps(ports))'
    process=await asyncio.create_subprocess_exec('ssh',*SSH,args.ssh,'python3 -c '+shlex.quote(code),stdout=asyncio.subprocess.PIPE,stderr=asyncio.subprocess.PIPE)
    try:out,error=await asyncio.wait_for(process.communicate(),30)
    finally:
        if process.returncode is None:process.kill();await process.wait()
    assert process.returncode==0,error.decode()
    ports=json.loads(out);assert len(ports)>=count,'No common private test ports'
    return ports[:count]

def digest(path):return hashlib.sha256(Path(path).read_bytes()).hexdigest()

async def remote(args,action):
    p=await asyncio.create_subprocess_exec('ssh',*SSH,args.ssh,'python3 '+shlex.quote(args.remote+'/observe.py')+' '+action,stdout=asyncio.subprocess.PIPE,stderr=asyncio.subprocess.PIPE)
    out,err=await asyncio.wait_for(p.communicate(),45)
    assert p.returncode==0,(action,err.decode());return json.loads(out)

class Changes:
    def __init__(self):self.last=None;self.count=0;self.at=0
    def datachange_notification(self,node,value,data):self.last=value;self.count+=1;self.at=time.monotonic()

async def run(args):
    assert 1<=args.latency_samples<=1000000 and 1<=args.retained_samples<=4096
    result=dict(ok=False,mode=args.mode,startedAt=time.time(),driverSha256=digest(__file__),stages=[],environment='Independent asyncua clients on Windows; native ARM fixture on 192.168.0.159; loopback-only SSH. Includes transport/client latency, excludes handshakes from steady-state CPU. No maximum-throughput claim.')
    result['peerRenewalPolicy']=args.peer_renewal
    sample_file=Path(args.json).with_suffix('.samples.jsonl').open('w',encoding='utf-8')
    rt=await Runtime().start('python3 '+shlex.quote(args.remote+'/child.py')+' '+args.mode,args.ssh)
    resources=await rt.request('resources');result['baselineResources']=resources
    try:
        with tempfile.TemporaryDirectory(prefix='ua-load-') as tmp:
            scert,skey=credentials(tmp,'server','urn:gateway:test:server');ccert,ckey=credentials(tmp,'client','urn:gateway:test:client')
            for count,servers,duration,interval,subscribe in [(16,1,args.stage_seconds,.2,False),(32,1,args.soak_seconds,.2,True),(128,4,args.capacity_seconds,.5,False)]:
                if count>args.maximum_sessions:continue
                ids=[];clients=[];handlers=[];subscriptions=[];samples=collections.deque(maxlen=args.retained_samples);latencies=collections.deque(maxlen=args.latency_samples);calls=0;sample_count=0;checkpoints=[]
                async with contextlib.AsyncExitStack() as stack:
                    try:
                        urls=[];ports=await common_ports(args,servers)
                        for i in range(servers):
                            port=ports[i];url=f'opc.tcp://127.0.0.1:{port}/gateway';urls.append(url);name='load%d'%i;ids.append(name)
                            cfg=dict(endpointUrl=url,listenAddress='127.0.0.1',maxConnections=count//servers,allowedClients=['127.0.0.1/32'],securityPolicy='Basic256Sha256' if i%2 else 'Aes256_Sha256_RsaPss',certificate=cert_pem(scert),privateKey=skey.read_text(),namespaceUri='urn:gateway:test:load',trustedPeers=[dict(certificate=cert_pem(ccert),allowWrite=False)],mappings=[dict(key='p%d'%j,name='Point %d'%j,type='float64',source='local',initial=float(j),writable=j==31) for j in range(32)])
                            await rt.request('start',id=name,plugin=name,native=dict(protocol='opcua-server'),config=cfg,tools=[dict(name='read_status'),dict(name='opcua_set_values')])
                            await rt.wait(name,lambda s:s.get('data',{}).get('state')=='listening')
                            await stack.enter_async_context(Tunnel(args.ssh,port))
                        async def connect(i):
                            client_type=DeadlineClient if args.peer_renewal=='token-deadline' else Client
                            c=client_type(urls[i],timeout=25);c.application_uri='urn:gateway:test:client';c.secure_channel_timeout=args.token_ms
                            await c.set_security(SecurityPolicyBasic256Sha256 if i%2 else SecurityPolicyAes256Sha256RsaPss,str(ccert),str(ckey),server_certificate=str(scert),mode=ua.MessageSecurityMode.SignAndEncrypt)
                            try:await c.connect()
                            except BaseException:
                                await c.disconnect();raise
                            clients.append(c)
                        for batch in range(count//servers//4):
                            await asyncio.sleep(1.05)
                            outcomes=await asyncio.gather(*(connect(i) for i in range(servers) for _ in range(4)),return_exceptions=True)
                            assert not any(isinstance(v,BaseException) for v in outcomes),[repr(v) for v in outcomes]
                        for name in ids:await rt.wait(name,lambda s:s.get('data',{}).get('sessions')==count//servers)
                        if subscribe:
                            for c in clients:
                                h=Changes();sub=await c.create_subscription(100,h);await sub.subscribe_data_change(c.get_node('ns=2;s=p31'));handlers.append(h);subscriptions.append(sub)
                        nodes=[[c.get_node('ns=2;s=p%d'%j) for j in range(31)] for c in clients]
                        async def read(c,n):
                            start=time.monotonic();values=await c.read_values(n);assert values==[float(j) for j in range(31)],values
                            return (time.monotonic()-start)*1000
                        await asyncio.gather(*(read(c,n) for c,n in zip(clients,nodes)))
                        original_tokens=[c.uaclient.protocol._connection.security_token.TokenId for c in clients]
                        last_tokens=list(original_tokens);renewals=[0]*count
                        initial=await remote(args,'sample');health=await remote(args,'check');start=time.monotonic();cycle=0;next_sample=0;next_value=0;sent=31;notification_latency=[]
                        print(json.dumps(dict(event='stage_started',sessions=count,servers=servers,seconds=duration,resources=await rt.request('resources'))),flush=True)
                        while time.monotonic()-start<duration:
                            latencies.extend(await asyncio.gather(*(read(c,n) for c,n in zip(clients,nodes))));calls+=count;elapsed=time.monotonic()-start
                            if subscribe and elapsed>=next_value:
                                sent+=1;changed=time.monotonic();await rt.request('call',id=ids[0],tool='opcua_set_values',arguments=dict(values=[dict(key='p31',value=sent)]))
                                while not all(h.last==sent for h in handlers):
                                    assert time.monotonic()-changed<5,[(h.last,h.count) for h in handlers]
                                    await asyncio.sleep(.01)
                                notification_latency.append((time.monotonic()-changed)*1000);next_value=time.monotonic()-start+1
                            if elapsed>=next_sample:
                                states=[(await rt.request('inspect',id=name))['data'] for name in ids]
                                assert all(s['connections']==count//servers and s['sessions']==count//servers and not s['errors'] and not s['rejectedConnections'] for s in states),states
                                measured=await remote(args,'sample');assert measured['availableKiB']>65536,measured
                                tokens=[c.uaclient.protocol._connection.security_token.TokenId for c in clients]
                                for index,token in enumerate(tokens):
                                    if token!=last_tokens[index]:renewals[index]+=1;last_tokens[index]=token
                                guard=await remote(args,'check');row=dict(at=round(elapsed,3),sessions=count,process=measured,resources=await rt.request('resources'),production=guard,observedRenewals=renewals[:],states=[{k:s[k] for k in ('connections','sessions','errors','rejectedConnections')} for s in states]);samples.append(row);sample_count+=1
                                sample_file.write(json.dumps(row)+'\n');sample_file.flush()
                                print(json.dumps(dict(event='progress',sessions=count,seconds=round(elapsed,1),cpuSeconds=measured['cpuSeconds']-initial['cpuSeconds'],memory=measured['memory'],availableKiB=measured['availableKiB'])),flush=True);next_sample=elapsed+15
                            if elapsed>=3600*(len(checkpoints)+1):
                                checkpoint=dict(ok=True,sessions=count,seconds=round(elapsed,3),hours=len(checkpoints)+1,readRequests=calls,observedRenewals=renewals[:],resources=await rt.request('resources'));checkpoints.append(checkpoint)
                                Path(args.json).with_suffix('.checkpoints.json').write_text(json.dumps(checkpoints,indent=2)+'\n',encoding='utf-8')
                            cycle+=1;await asyncio.sleep(max(0,start+cycle*interval-time.monotonic()))
                        elapsed=time.monotonic()-start;final=await remote(args,'sample');latencies=sorted(latencies)
                        # Check a real negotiated-channel renewal, rather than
                        # inferring one from uptime or the requested lifetime.
                        tokens=[c.uaclient.protocol._connection.security_token.TokenId for c in clients]
                        if duration>args.token_ms/1000:assert all(x!=y for x,y in zip(tokens,original_tokens)),(original_tokens,tokens)
                        if subscribe:assert all(h.count>=len(notification_latency)+1 for h in handlers),[h.count for h in handlers]
                        stage=dict(ok=True,sessions=count,serverInstances=servers,seconds=round(elapsed,3),requestedIntervalMs=interval*1000,readRequests=calls,valuesRead=calls*31,valuesPerSecond=round(calls*31/elapsed,1),cpuPercentOneCore=round(100*(final['cpuSeconds']-initial['cpuSeconds'])/elapsed,2),latencyMs=dict(p50=round(latencies[len(latencies)//2],2),p95=round(latencies[int(len(latencies)*.95)],2),max=round(max(latencies),2),scope='Most recent bounded samples',samples=len(latencies)),originalTokenIds=original_tokens,tokenIds=tokens,observedRenewals=renewals,subscriptionNotifications=[h.count for h in handlers],samples=list(samples),samplesRecorded=sample_count,completedHourCheckpoints=checkpoints)
                        result['stages'].append(stage)
                        stage['renewalScheduling']=dict(policy=args.peer_renewal,requests=sum(getattr(c,'renewal_requests',0) for c in clients),maximumLateMs=round(max(getattr(c,'renewal_late_ms',0) for c in clients),3),maximumTokenAgeAtRequestMs=round(max(getattr(c,'renewal_age_ms',0) for c in clients),3))
                        stage['localUpdates']=len(notification_latency);stage['notificationLatencyMsMax']=round(max(notification_latency),2) if notification_latency else None
                    finally:
                        await asyncio.gather(*(s.delete() for s in subscriptions),return_exceptions=True)
                        outcomes=await asyncio.gather(*(c.disconnect() for c in clients),return_exceptions=True)
                        result.setdefault('disconnectErrors',[]).extend(repr(v) for v in outcomes if isinstance(v,BaseException))
                        for name in ids:await rt.request('stop',id=name)
                await asyncio.sleep(.5);released=await rt.request('resources');assert released['fds']==resources['fds'] and released['threads']<=resources['threads']+3,released
                result['stages'][-1]['releasedResources']=released
                print(json.dumps(dict(event='stage_passed',sessions=count,resources=released)),flush=True)
            result['productionAfter']=await remote(args,'check');result['ok']=True
    except BaseException as e:
        result['error']=repr(e);result['traceback']=traceback.format_exc();raise
    finally:
        try:await rt.close()
        except BaseException as e:result['ok']=False;result['fixtureExitError']=repr(e);raise
        finally:
            sample_file.close();result['finishedAt']=time.time();Path(args.json).write_text(json.dumps(result,indent=2)+'\n',encoding='utf-8')
    print(json.dumps(dict(ok=True,stages=[{k:v for k,v in s.items() if k not in ('samples','tokenIds','subscriptionNotifications')} for s in result['stages']])),flush=True)

if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--ssh',required=True);p.add_argument('--remote',required=True);p.add_argument('--json',required=True);p.add_argument('--mode',choices=['normal','san'],default='normal');p.add_argument('--maximum-sessions',type=int,default=128);p.add_argument('--stage-seconds',type=float,default=30);p.add_argument('--soak-seconds',type=float,default=600);p.add_argument('--capacity-seconds',type=float,default=120);p.add_argument('--token-ms',type=int,default=60000);p.add_argument('--latency-samples',type=int,default=100000);p.add_argument('--retained-samples',type=int,default=256)
    p.add_argument('--peer-renewal',choices=['token-deadline','asyncua-default'],default='token-deadline',help='Independent test-peer scheduling only; server expiry and token lifetime are unchanged')
    logging.basicConfig(level=logging.ERROR);asyncio.run(run(p.parse_args()))
