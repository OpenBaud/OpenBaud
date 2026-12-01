"""Opt-in, bounded loopback load/soak with independent asyncio/OpenSSL clients.

The client count includes one publisher. Other connections subscribe at QoS1.
No production instance/configuration or physical device is used. Keepalives,
payload sequences, PUBACK/QoS2 exchanges and resource recovery are checked.
"""
import argparse,asyncio,collections,hashlib,importlib.util,json,os,pathlib,resource,ssl,struct,tempfile,time,traceback
from test_secure_mqtt import create_ca,issue
from test_mqtt_broker import frame,string
from test_tls_server import context
ROOT=pathlib.Path(__file__).resolve().parents[1]
TOPIC='load/data'
def payload(seq,size):return struct.pack('!Q',seq)+(bytes(range(256))*((size+255)//256))[:size-8]
async def packet(reader):
    header=(await reader.readexactly(1))[0];size=0;mult=1
    for _ in range(4):
        byte=(await reader.readexactly(1))[0];size+=(byte&127)*mult
        if not byte&128:break
        mult*=128
    else:raise AssertionError('bad MQTT remaining length')
    assert size<=65536
    return header,await reader.readexactly(size)
class Peer:
    def __init__(self,ctx,port,name,size,last=0):
        self.ctx=ctx;self.port=port;self.name=name;self.size=size;self.last=last;self.messages=0;self.duplicates=0;self.errors=[];self.pending={};self.ident=0;self.writer=None;self.tasks=[];self.closing=False;self.hold_acks=False;self.held_acks=set()
    async def open(self,subscribe):
        try:
            self.reader,self.writer=await asyncio.wait_for(asyncio.open_connection('127.0.0.1',self.port,ssl=self.ctx,server_hostname='localhost',ssl_handshake_timeout=45),60)
            self.writer.write(frame(0x10,b'\0\x04MQTT\x04\xc2\0\x3c'+string(self.name)+string('test-user')+string('test-password')));await self.writer.drain()
            assert await asyncio.wait_for(packet(self.reader),15)==(0x20,b'\0\0')
            self.tasks=[asyncio.create_task(self.receive()),asyncio.create_task(self.keepalive())]
            if subscribe:await self.exchange(0x82,struct.pack('!H',1)+string(TOPIC)+b'\x01',9,1)
            return self
        except BaseException:
            await self.close(False);raise
    async def exchange(self,header,body,kind,ident):
        key=(kind,ident);assert key not in self.pending
        future=asyncio.get_running_loop().create_future();self.pending[key]=future
        try:
            self.writer.write(frame(header,body));await self.writer.drain();return await asyncio.wait_for(future,30)
        finally:self.pending.pop(key,None)
    async def receive(self):
        try:
            while True:
                header,body=await packet(self.reader);kind=header>>4
                if kind==3:
                    n=int.from_bytes(body[:2],'big');assert body[2:2+n]==TOPIC.encode();qos=(header>>1)&3;assert qos==1
                    ident=int.from_bytes(body[n+2:n+4],'big');data=body[n+4:];assert len(data)==self.size
                    seq=int.from_bytes(data[:8],'big');assert data==payload(seq,self.size)
                    if seq<=self.last and header&8:self.duplicates+=1
                    else:assert seq==self.last+1,(self.name,self.last,seq);self.last=seq;self.messages+=1
                    if self.hold_acks:self.held_acks.add(ident)
                    else:self.writer.write(frame(0x40,struct.pack('!H',ident)));await self.writer.drain()
                else:
                    assert kind in (4,5,7,9,13),(header,body)
                    ident=0 if kind==13 else int.from_bytes(body[:2],'big');future=self.pending.get((kind,ident));assert future is not None,(self.name,kind,ident)
                    if kind==9:assert body[2:]==b'\x01',body
                    elif kind==13:assert not body
                    else:assert len(body)==2
                    if not future.done():future.set_result(body)
        except asyncio.CancelledError:pass
        except BaseException as e:
            if not self.closing:
                self.errors.append(repr(e))
                for future in self.pending.values():
                    if not future.done():future.set_exception(ConnectionError(repr(e)))
    async def keepalive(self):
        try:
            while True:await asyncio.sleep(20);await self.exchange(0xc0,b'',13,0)
        except asyncio.CancelledError:pass
        except BaseException as e:
            if not self.closing:self.errors.append('keepalive: '+repr(e))
    async def publish(self,seq,qos):
        self.ident=self.ident%65535+1;ident=self.ident;body=string(TOPIC)+struct.pack('!H',ident)+payload(seq,self.size)
        await self.exchange(0x30|(qos<<1),body,4 if qos==1 else 5,ident)
        if qos==2:await self.exchange(0x62,struct.pack('!H',ident),7,ident)
    async def release_acks(self):
        self.hold_acks=False
        for ident in self.held_acks:self.writer.write(frame(0x40,struct.pack('!H',ident)))
        self.held_acks.clear();await self.writer.drain()
    async def close(self,graceful=True):
        self.closing=True
        for task in self.tasks:task.cancel()
        if self.tasks:await asyncio.gather(*self.tasks,return_exceptions=True)
        for future in self.pending.values():future.cancel()
        if self.writer:
            if graceful:
                try:self.writer.write(frame(0xe0));await asyncio.wait_for(self.writer.drain(),3)
                except (OSError,asyncio.TimeoutError):pass
                self.writer.close()
                try:await asyncio.wait_for(self.writer.wait_closed(),3)
                except (OSError,asyncio.TimeoutError):self.writer.transport.abort()
            else:self.writer.transport.abort()
class Fixture:
    async def start(self,binary,log):
        self.log=log.open('w');self.proc=await asyncio.create_subprocess_exec(str(binary),stdin=asyncio.subprocess.PIPE,stdout=asyncio.subprocess.PIPE,stderr=self.log);self.lock=asyncio.Lock();return self
    async def request(self,action,expected=0,**fields):
        async with self.lock:
            self.proc.stdin.write((json.dumps(dict(action=action,**fields))+'\n').encode());await self.proc.stdin.drain()
            line=await asyncio.wait_for(self.proc.stdout.readline(),35);assert line,(action,self.proc.returncode)
            value=json.loads(line);assert value['status']==expected,(action,value);return value['result']
    async def status(self):return await self.request('call',id='load',tool='read_status',arguments={})
    async def wait(self,predicate,timeout=30):
        end=time.monotonic()+timeout;last={}
        while time.monotonic()<end:
            last=await self.status()
            if predicate(last):return last
            await asyncio.sleep(.05)
        raise AssertionError(last)
    async def close(self):
        self.proc.stdin.close();await asyncio.wait_for(self.proc.wait(),45);self.log.close();assert self.proc.returncode==0,self.proc.returncode
def process(pid):
    root=pathlib.Path('/proc/%d'%pid);values=root.joinpath('stat').read_text().rsplit(')',1)[1].split()
    memory={x.split(':',1)[0]:int(x.split(':',1)[1].split()[0]) for x in root.joinpath('status').read_text().splitlines() if x.split(':',1)[0] in ('VmRSS','VmHWM','Threads')}
    return dict(pid=pid,cpuSeconds=(int(values[11])+int(values[12]))/os.sysconf('SC_CLK_TCK'),fds=len(list(root.joinpath('fd').iterdir())),**memory)
async def run(args):
    assert all(2<=n<=4096 for n in args.clients) and 8<=args.payload_bytes<=8192 and args.seconds>0 and 1<=args.concurrency<=128 and 1<=args.reconnect_concurrency<=128 and args.interval>=0
    soft,hard=resource.getrlimit(resource.RLIMIT_NOFILE);assert hard>=16384
    if soft<16384:resource.setrlimit(resource.RLIMIT_NOFILE,(16384,hard))
    started=time.monotonic();result=dict(ok=False,startedAt=time.time(),stages=[],driverSha256=hashlib.sha256(pathlib.Path(__file__).read_bytes()).hexdigest(),fixtureSha256=hashlib.sha256(args.fixture.read_bytes()).hexdigest(),payloadBytes=args.payload_bytes,scope='Loopback TLS1.2/RSA2048; independent OpenSSL clients share target CPU; total connections include one publisher. Not a LAN throughput or real-device claim.')
    fixture=await Fixture().start(args.fixture,args.json.with_suffix('.server.log'));baseline=await fixture.request('resources');clients=[];guard=None;monitor=None;monitor_errors=[];samples=0;peaks={};phase='starting'
    if args.guard:
        spec=importlib.util.spec_from_file_location('production_guard',args.guard);guard=importlib.util.module_from_spec(spec);spec.loader.exec_module(guard)
    def memory_guard():
        available=int(next(v.split()[1] for v in pathlib.Path('/proc/meminfo').read_text().splitlines() if v.startswith('MemAvailable:')));assert available>=args.minimum_available_kib,available;return available
    async def watch():
        nonlocal samples
        next_health=0
        try:
            with args.json.with_suffix('.samples.jsonl').open('w') as output:
                while True:
                    available=memory_guard();server=process(fixture.proc.pid);driver=process(os.getpid());samples+=1
                    for label,obj in (('server',server),('driver',driver)):
                        peaks[label]={k:max(peaks.get(label,{}).get(k,0),obj[k]) for k in ('VmRSS','VmHWM','Threads','fds')}
                    row=dict(time=time.time(),elapsed=round(time.monotonic()-started,3),phase=phase,availableKiB=available,server=server,driver=driver)
                    if guard and time.monotonic()>=next_health:
                        row['production']=await asyncio.get_running_loop().run_in_executor(None,lambda:guard.verify(full=True));next_health=time.monotonic()+30
                    output.write(json.dumps(row)+'\n');output.flush();await asyncio.sleep(1)
        except asyncio.CancelledError:pass
        except BaseException as e:monitor_errors.append(repr(e))
    def check():
        assert not monitor_errors,monitor_errors
        assert not any(c.errors for c in clients),[(c.name,c.errors) for c in clients if c.errors]
    try:
        if guard:result['productionBefore']=guard.verify(full=True)
        monitor=asyncio.create_task(watch())
        with tempfile.TemporaryDirectory(prefix='gw-broker-load-') as tmp:
            directory=pathlib.Path(tmp);ca,ca_key=create_ca(directory,'LoadRoot');cert,key=issue(directory,'localhost',ca,ca_key);ctx=context(ca)
            with __import__('socket').socket() as temporary:temporary.bind(('127.0.0.1',0));port=temporary.getsockname()[1]
            for count in args.clients:
                phase='admission-%d'%count
                cfg=dict(listenAddress='127.0.0.1',port=port,maxConnections=count,certificate=cert.read_text(),privateKey=key.read_text(),accounts=[dict(username='test-user',password='test-password',clientPrefix='load-',allTopics=True)])
                # The product has a minimum configured cap of 16.
                cfg['maxConnections']=max(16,count)
                await fixture.request('start',id='load',plugin='load',native=dict(protocol='mqtt-broker'),config=cfg,tools=[dict(name='read_status')]);await fixture.wait(lambda s:s.get('state')=='listening')
                async def connect_all(last=0,concurrency=args.concurrency):
                    semaphore=asyncio.Semaphore(concurrency);arr=[None]*count;attempts=collections.Counter()
                    async def one(index):
                        async with semaphore:
                            for attempt in range(8):
                                memory_guard();c=Peer(ctx,port,'load-%d'%index,args.payload_bytes,last);attempts['attempts']+=1
                                try:
                                    arr[index]=await c.open(index>0);attempts['connected']+=1
                                    if attempts['connected']%128==0:print(json.dumps(dict(event='admission-progress',phase=phase,connected=attempts['connected'],total=count,attempts=attempts['attempts'])),flush=True)
                                    return
                                except Exception:
                                    if attempt==7:raise
                                    attempts['retries']+=1;await asyncio.sleep(min(5,.3*2**attempt)*(1+(index%17)/32))
                    outcomes=await asyncio.gather(*(one(i) for i in range(count)),return_exceptions=True)
                    if any(isinstance(v,BaseException) for v in outcomes):
                        await asyncio.gather(*(v.close(False) for v in arr if v),return_exceptions=True)
                        raise AssertionError([repr(v) for v in outcomes if isinstance(v,BaseException)][:8])
                    return arr,dict(attempts)
                begin=time.monotonic();clients,admission=await connect_all();admission_seconds=time.monotonic()-begin
                await fixture.wait(lambda s:s['connections']==count and s['subscriptions']==count-1);check()
                original=await fixture.status();initial=process(fixture.proc.pid);latencies=collections.deque(maxlen=100000);deliveries=0;seq=0;steady=time.monotonic();next_log=0;checkpoints=[]
                phase='steady-%d'%count;print(json.dumps(dict(event='stage-started',clients=count,admissionSeconds=round(admission_seconds,3),durationSeconds=args.seconds)),flush=True)
                async def roundtrip():
                    nonlocal seq,deliveries
                    check();seq+=1;begin=time.monotonic();await clients[0].publish(seq,2 if seq%3==0 else 1)
                    deadline=time.monotonic()+30
                    while not all(c.last==seq for c in clients[1:]):
                        check();assert time.monotonic()<deadline,[(c.name,c.last,c.errors) for c in clients[1:] if c.last!=seq][:4];await asyncio.sleep(.005)
                    latencies.append((time.monotonic()-begin)*1000);deliveries+=count-1
                while time.monotonic()-steady<args.seconds:
                    await roundtrip();elapsed=time.monotonic()-steady
                    if elapsed>=next_log:
                        state=await fixture.status();assert state['connections']==count and state['tlsFailures']==original['tlsFailures'] and not state.get('error') and not state['blocked'] and not state['authRefused'] and not state['denied'] and not state['willDropped'],state
                        print(json.dumps(dict(event='progress',clients=count,seconds=round(elapsed,1),publications=seq,deliveries=deliveries,resources=process(fixture.proc.pid))),flush=True);next_log=elapsed+30
                    if elapsed>=3600*(len(checkpoints)+1):
                        checkpoint=dict(ok=True,hours=len(checkpoints)+1,seconds=round(elapsed,3),publications=seq,deliveries=deliveries,resources=process(fixture.proc.pid));checkpoints.append(checkpoint)
                        args.json.with_suffix('.checkpoints.json').write_text(json.dumps(checkpoints,indent=2)+'\n')
                        if len(checkpoints)==1:args.json.with_suffix('.one-hour.json').write_text(json.dumps(checkpoint,indent=2)+'\n')
                    await asyncio.sleep(args.interval)
                elapsed=time.monotonic()-steady;final=process(fixture.proc.pid);state=await fixture.status();latencies=sorted(latencies)
                assert all(c.messages==seq for c in clients[1:]);check()
                stage=dict(ok=True,clients=count,subscribers=count-1,admissionSeconds=round(admission_seconds,3),admission=admission,seconds=round(elapsed,3),publications=seq,deliveries=deliveries,cpuPercentOneCore=round(100*(final['cpuSeconds']-initial['cpuSeconds'])/elapsed,2),deliveryLatencyMs=dict(p50=latencies[len(latencies)//2],p95=latencies[int(len(latencies)*.95)],max=max(latencies),samples=len(latencies),scope='Most recent bounded samples'),status=state,resources=final,completedHourCheckpoints=checkpoints)
                if args.slow_consumer:
                    phase='slow-consumer-%d'%count;clients[1].hold_acks=True;before=await fixture.status();slow_started=time.monotonic();held=None
                    # Stop acknowledging one consumer. Fill only its bounded
                    # logical queue, and require the publisher ACK to wait for
                    # a complete fanout reservation, then resume without loss.
                    for _ in range(80):
                        seq+=1;task=asyncio.create_task(clients[0].publish(seq,1));deadline=time.monotonic()+30
                        while not task.done():
                            check();assert time.monotonic()<deadline
                            state=await fixture.status()
                            if state['blocked']>before['blocked']:held=task;break
                            await asyncio.sleep(.02)
                        if held:break
                        await task
                        # Keep the other consumers current so this measures
                        # one slow consumer, not an unbounded fanout burst.
                        deadline=time.monotonic()+30
                        while not all(c.last==seq for c in clients[2:]):
                            check();assert time.monotonic()<deadline;await asyncio.sleep(.005)
                    assert held is not None,'slow consumer did not apply backpressure'
                    blocked_seq=seq;await asyncio.sleep(.25);check();assert not held.done(),'PUBACK escaped before fanout could commit'
                    assert all(c.last<blocked_seq for c in clients[1:]),'partially committed fanout'
                    await clients[1].release_acks();await held
                    deadline=time.monotonic()+30
                    while not all(c.last==seq for c in clients[1:]):
                        check();assert time.monotonic()<deadline;await asyncio.sleep(.005)
                    assert all(c.messages==seq for c in clients[1:]);stage['slowConsumer']=dict(ok=True,seconds=round(time.monotonic()-slow_started,3),blockedSequence=blocked_seq,blockedCount=(await fixture.status())['blocked']-before['blocked'],allMessagesDelivered=True)
                if args.reconnect:
                    phase='storm-%d'%count;before=sum(c.messages for c in clients);await asyncio.gather(*(c.close(False) for c in clients));clients=[]
                    await fixture.wait(lambda s:s['connections']==0 and s['sessions']==0 and s['queued']==0)
                    begin=time.monotonic();clients,attempts=await connect_all(seq,args.reconnect_concurrency);stage['concentratedReconnect']=dict(seconds=round(time.monotonic()-begin,3),clients=count,concurrency=args.reconnect_concurrency,**attempts)
                    await fixture.wait(lambda s:s['connections']==count);check();phase='post-storm-%d'%count
                    for _ in range(6):await roundtrip()
                    stage['postReconnectDeliveries']=sum(c.messages for c in clients);assert stage['postReconnectDeliveries']==6*(count-1)
                phase='cleanup-%d'%count;await asyncio.gather(*(c.close() for c in clients));clients=[]
                await fixture.wait(lambda s:s['connections']==s['sessions']==s['queued']==0)
                await fixture.request('stop',id='load');await fixture.request('remove',id='load');await asyncio.sleep(.3)
                released=await fixture.request('resources');assert released['fds']==baseline['fds'] and released['threads']==baseline['threads'],(baseline,released)
                stage['releasedResources']=released;result['stages'].append(stage);print(json.dumps(dict(event='stage-passed',clients=count,resources=released)),flush=True)
        check()
        if guard:result['productionAfter']=guard.verify(full=True)
        result['ok']=True
    except BaseException as e:result['error']=repr(e);result['traceback']=traceback.format_exc();raise
    finally:
        if monitor:monitor.cancel();await asyncio.gather(monitor,return_exceptions=True)
        await asyncio.gather(*(c.close(False) for c in clients),return_exceptions=True)
        try:await fixture.close()
        except BaseException as e:result['ok']=False;result['fixtureExitError']=repr(e);raise
        finally:
            if monitor_errors:result['ok']=False
            result.update(finishedAt=time.time(),seconds=round(time.monotonic()-started,3),samplesRecorded=samples,resourcePeaks=peaks,monitorErrors=monitor_errors)
            args.json.write_text(json.dumps(result,indent=2)+'\n',encoding='utf-8')
    assert result['ok'],result
    print(json.dumps(dict(ok=True,stages=len(result['stages']),seconds=result['seconds'])),flush=True)
if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--fixture',type=pathlib.Path,default=ROOT/'tests/plugin_runtime_fixture');p.add_argument('--clients',type=lambda v:[int(n) for n in v.split(',')],default=[512,1024,4096]);p.add_argument('--seconds',type=float,default=120);p.add_argument('--payload-bytes',type=int,default=4096);p.add_argument('--interval',type=float,default=.5);p.add_argument('--concurrency',type=int,default=32);p.add_argument('--reconnect-concurrency',type=int,default=128);p.add_argument('--reconnect',action='store_true');p.add_argument('--slow-consumer',action='store_true');p.add_argument('--json',type=pathlib.Path,required=True);p.add_argument('--guard',type=pathlib.Path);p.add_argument('--minimum-available-kib',type=int,default=400000);asyncio.run(run(p.parse_args()))
