#!/usr/bin/env python3
"""Independent Python wire client against the real native runtime, loopback only."""
import argparse,copy,json,os,pathlib,select,socket,struct,subprocess,tempfile,time
ROOT=pathlib.Path(__file__).resolve().parents[1]

def port():
    with socket.socket() as s:s.bind(('127.0.0.1',0));return s.getsockname()[1]
def mapping(key='value',area='holding',address=0,type='uint16',initial=11,writable=True,**kw):
    return dict(key=key,name=key,unit='',area=area,address=address,type=type,
                byteOrder='ABCD' if type in ('int32','uint32','float32') else 'AB',source='local',initial=initial,writable=writable,**kw)
def config(**kw):
    return dict(listenAddress='127.0.0.1',port=port(),unitId=1,maxConnections=64,idleTimeoutSec=60,
                allowedClients=['127.0.0.1/32'],mappings=[mapping()],**kw)
def receive(s,n):
    out=b''
    while len(out)<n:
        part=s.recv(n-len(out));assert part,('early EOF',len(out),n);out+=part
    return out
class Client:
    def __init__(self,port,source=None):
        self.socket=socket.socket();self.socket.settimeout(3)
        if source:self.socket.bind((source,0))
        self.socket.connect(('127.0.0.1',port));self.transaction=0
    def frame(self,pdu,unit=1):
        self.transaction=(self.transaction+1)&65535
        return struct.pack('>HHHB',self.transaction,0,len(pdu)+1,unit)+pdu
    def response(self,transaction=None,unit=1):
        tid,pid,length,uid=struct.unpack('>HHHB',receive(self.socket,7));assert pid==0 and 2<=length<=254 and uid==unit,(tid,pid,length,uid)
        if transaction is not None:assert tid==transaction,(tid,transaction)
        return receive(self.socket,length-1)
    def call(self,pdu,expected=None,unit=1):
        self.socket.sendall(self.frame(pdu,unit));response=self.response(self.transaction,unit)
        if expected is not None:assert response==expected,(pdu,response,expected)
        return response
    def close(self):self.socket.close()
class Runtime:
    def __init__(self,fixture):
        self.errors=tempfile.TemporaryFile(mode='w+t')
        self.child=subprocess.Popen([str(fixture)],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=self.errors,text=True,bufsize=1)
    def request(self,action,expected=0,**kw):
        self.child.stdin.write(json.dumps(dict(action=action,**kw))+'\n');self.child.stdin.flush()
        assert select.select([self.child.stdout],[],[],15)[0],('runtime timeout',action)
        line=self.child.stdout.readline();assert line,(action,self.child.poll());result=json.loads(line)
        if expected is not None:assert result['status']==expected,(action,result)
        return result['result']
    def start(self,id,cfg,**kw):
        return self.request('start',id=id,plugin='modbus-server-test',version='1.0.0',native={'protocol':'modbus-tcp-server'},config=cfg,
                            tools=[{'name':'read_status'},{'name':'set_values'}],**kw)
    def wait(self,id,condition,timeout=10):
        deadline=time.monotonic()+timeout;last={}
        while time.monotonic()<deadline:
            last=self.request('inspect',id=id)
            if condition(last):return last
            time.sleep(.025)
        raise AssertionError((id,last))
    def ready(self,id):return self.wait(id,lambda s:s.get('data',{}).get('state')=='listening')
    def set(self,id,values,expected=0):return self.request('call',id=id,tool='set_values',arguments={'values':values},expected=expected)
    def close(self):
        self.child.stdin.close();self.child.wait(timeout=30);self.errors.seek(0);errors=self.errors.read();self.errors.close()
        assert self.child.returncode==0,errors
        assert 'ERROR: AddressSanitizer' not in errors and 'runtime error:' not in errors,errors

def check_write_time(rt,instance,value,write):
    start_ms=time.time_ns()//1_000_000
    write()
    end_ms=time.time_ns()//1_000_000
    state=rt.wait(instance,lambda s:s['data']['channels'][0]['value']==value)
    point=state['data']['channels'][0]
    assert start_ms<=point['timestampMs']==point['writtenAtMs']<=end_ms,(start_ms,point,end_ms)
    return point

def main():
    parser=argparse.ArgumentParser();parser.add_argument('--fixture',type=pathlib.Path,default=ROOT/'tests/plugin_runtime_fixture');parser.add_argument('--json',type=pathlib.Path);args=parser.parse_args()
    rt=Runtime(args.fixture);results=[];clients=[]
    def passed(name):results.append({'case':name,'ok':True});print('PASS '+name,flush=True)
    def client(cfg,source=None):c=Client(cfg['port'],source);clients.append(c);return c
    def read(value):return b'\x03\x02'+struct.pack('>H',value)
    try:
        base=config();bad=[]
        for key,value in [('listenAddress','localhost'),('port',0),('unitId',0),('maxConnections',257),('idleTimeoutSec',9),('allowedClients',[]),('allowedClients',['127.0.0.1/33'])]:
            c=copy.deepcopy(base);c[key]=value;bad.append(c)
        for rows in ([mapping(),mapping()], [mapping('v',type='uint32',address=65535)],
                     [mapping('v',type='uint16',initial=65536)], [mapping('v',area='input',writable=True)],
                     [mapping('v',type='float32',initial=1e99)]):
            c=copy.deepcopy(base);c['mappings']=rows;bad.append(c)
        for cfg in bad:rt.start('invalid',cfg,expected=422);rt.request('remove',id='invalid')
        with socket.socket() as occupied:
            occupied.bind(('127.0.0.1',0));occupied.listen();trial=copy.deepcopy(base);trial['port']=occupied.getsockname()[1]
            rt.start('trial',trial,trial=True);state=rt.wait('trial',lambda s:s.get('phase')=='trial_success')
            assert state['data']['state']=='configuration_verified';rt.request('remove',id='trial')
            for i in range(3):
                rt.start('occupied',trial);state=rt.wait('occupied',lambda s:s.get('phase')=='failed');assert state['error'] and state['data']['state']=='failed' and state['data']['error']==state['error'];rt.request('remove',id='occupied')
        passed('typed config rejects invalid maps; trials do not bind; startup errors remain coherent')

        cfg=config();cfg['mappings']=[mapping(),mapping('ro',address=1,initial=22,writable=False),
            mapping('float',address=2,type='float32',initial=1.25),mapping('signed',address=4,type='int32',initial=-5),
            mapping('input',area='input',initial=55,writable=False),mapping('coil',area='coil',type='bool',initial=0),
            mapping('coil2',area='coil',address=1,type='bool',initial=1),mapping('discrete',area='discrete',type='bool',initial=1,writable=False)]
        rt.start('server',cfg);rt.ready('server');c=client(cfg)
        c.call(bytes.fromhex('0300000002'),b'\x03\x04\x00\x0b\x00\x16');c.call(bytes.fromhex('0400000001'),b'\x04\x02\x00\x37')
        c.call(bytes.fromhex('0100000002'),b'\x01\x01\x02');c.call(bytes.fromhex('0200000001'),b'\x02\x01\x01')
        c.call(bytes.fromhex('050000ff00'),bytes.fromhex('050000ff00'));c.call(bytes.fromhex('0f000000020102'),bytes.fromhex('0f00000002'))
        c.call(bytes.fromhex('0600000063'),bytes.fromhex('0600000063'));c.call(bytes.fromhex('0300000001'),read(99))
        c.call(bytes.fromhex('10000000020400010002'),b'\x90\x02');c.call(bytes.fromhex('0300000001'),read(99))
        c.call(bytes.fromhex('0600020001'),b'\x86\x03');c.call(bytes.fromhex('1000020002047fc00000'),b'\x90\x03')
        c.call(bytes.fromhex('10000200020440200000'),bytes.fromhex('1000020002'));c.call(bytes.fromhex('0300020002'),b'\x03\x04'+struct.pack('>f',2.5))
        c.call(bytes.fromhex('0300050001'),b'\x03\x02\xff\xfb');c.call(b'\x07',b'\x87\x01')
        passed('independent client covers all eight functions, permissions, 32-bit values and atomic failures')

        request=bytes.fromhex('0300000001')
        for split in range(1,12):
            frame=c.frame(request);c.socket.sendall(frame[:split]);time.sleep(.002);c.socket.sendall(frame[split:]);assert c.response(c.transaction)==read(99)
        frames=[c.frame(request) for _ in range(4096)];c.socket.sendall(b''.join(frames))
        for frame in frames:assert c.response(struct.unpack('>H',frame[:2])[0])==read(99)
        half=client(cfg);frames=[half.frame(request) for _ in range(64)];half.socket.sendall(b''.join(frames));half.socket.shutdown(socket.SHUT_WR)
        for frame in frames:assert half.response(struct.unpack('>H',frame[:2])[0])==read(99)
        assert half.socket.recv(1)==b'';half.close()
        passed('every stream split, 4096 pipelined requests and half-close drain preserve responses')

        for header in (bytes.fromhex('000100010006'),bytes.fromhex('000100000000'),bytes.fromhex('000100000001'),bytes.fromhex('0001000000ff'),bytes.fromhex('00010000ffff')):
            broken=client(cfg);broken.socket.sendall(header)
            try:assert broken.socket.recv(1)==b''
            except ConnectionResetError:pass
            broken.close()
        c.call(request,read(99));passed('invalid MBAP closes only the offending peer')
        for unit in (0,255):c.call(request,read(99),unit=unit)
        c.socket.sendall(c.frame(bytes.fromhex('0600000001'),unit=2));c.socket.settimeout(.2)
        try:c.socket.recv(1);raise AssertionError('wrong unit replied')
        except socket.timeout:pass
        c.socket.settimeout(3);c.call(request,read(99))
        denied=client(cfg,'127.0.0.2');denied.socket.sendall(denied.frame(request))
        try:assert denied.socket.recv(1)==b''
        except ConnectionResetError:pass
        denied.close();rt.wait('server',lambda s:s.get('data',{}).get('denied',0)>=1)
        passed('unit aliases echo correctly, mismatched units cannot write, CIDR rejects unauthorised peers')

        result=rt.set('server',[{'key':'value','value':123},{'key':'input','value':456}]);assert result=={'applied':True,'scope':'local','updated':2}
        c.call(request,read(123));c.call(bytes.fromhex('0400000001'),b'\x04\x02\x01\xc8')
        rt.set('server',[{'key':'value','value':222},{'key':'input','value':1e9}],expected=400);c.call(request,read(123))
        rt.set('server',[{'key':'value','value':222},{'key':'value','value':333}],expected=400);c.call(request,read(123))
        state=rt.wait('server',lambda s:s.get('data',{}).get('channels',[{}])[0].get('value')==123)
        assert state['data']['channels'][0]['writeResult']=='applied_local' and state['data']['channels'][0]['timestampMs']>0
        passed('local value tool updates input areas atomically and records applied-local outcomes')

        wire=check_write_time(rt,'server',124,lambda:c.call(bytes.fromhex('060000007c'),bytes.fromhex('060000007c')))
        time.sleep(.02)
        tool=check_write_time(rt,'server',123,lambda:rt.set('server',[dict(key='value',value=123)]))
        assert tool['timestampMs']>wire['timestampMs'] and tool['revision']==wire['revision']+1
        passed('TCP writes and local tool updates expose their actual wall-clock milliseconds')

        provider=config();rt.start('provider',provider);rt.ready('provider')
        native={'protocol':'modbus-tcp','points':[dict(key='collected',name='collected',type='uint16',function=3,address=0,byteOrder='AB')]}
        native_cfg=dict(unitId=1,pollInterval=.1,timeoutMs=300,channels={'device':dict(transport='tcp',host='127.0.0.1',port=provider['port'])})
        rt.request('start',id='collector',plugin='native-master',native=native,config=native_cfg,tools=[{'name':'read_status'}])
        rt.wait('collector',lambda s:s.get('data',{}).get('ok'))
        mirror=config();source=mapping('mirror',area='input',writable=False);source.update(source='instance',sourceInstance='collector',sourceKey='collected',maxAgeMs=3000);source.pop('initial');mirror['mappings']=[source]
        rt.start('mirror',mirror);rt.ready('mirror');m=client(mirror);m.call(bytes.fromhex('0400000001'),b'\x04\x02\x00\x0b')
        rt.set('provider',[{'key':'value','value':777}]);rt.wait('collector',lambda s:s.get('data',{}).get('channels',[{}])[0].get('value')==777)
        m.call(bytes.fromhex('0400000001'),b'\x04\x02\x03\x09');rt.set('mirror',[{'key':'mirror','value':1}],expected=400)
        rt.request('stop',id='provider');rt.wait('collector',lambda s:s.get('data',{}).get('ok') is False);m.call(bytes.fromhex('0400000001'),b'\x84\x04')
        rt.start('provider',provider);rt.ready('provider');rt.wait('collector',lambda s:s.get('data',{}).get('channels',[{}])[0].get('value')==11)
        m.call(bytes.fromhex('0400000001'),b'\x04\x02\x00\x0b');rt.request('stop',id='collector');m.call(bytes.fromhex('0400000001'),b'\x84\x04')
        rt.request('remove',id='collector');rt.request('remove',id='mirror');rt.request('remove',id='provider');m.close()
        passed('native collection and two servers share typed values; source failure/stop/recovery propagate')

        source_listener=socket.socket();source_listener.bind(('127.0.0.1',0));source_listener.listen();source_listener.settimeout(3)
        stale_cfg=copy.deepcopy(native_cfg);stale_cfg['pollInterval']=60;stale_cfg['channels']['device']['port']=source_listener.getsockname()[1]
        rt.request('start',id='slow-source',plugin='native-master',native=native,config=stale_cfg,tools=[{'name':'read_status'}])
        upstream,_=source_listener.accept();upstream.settimeout(3);frame=receive(upstream,12);upstream.sendall(frame[:4]+b'\x00\x05\x01\x03\x02\x00\x2a')
        rt.wait('slow-source',lambda s:s.get('data',{}).get('ok'))
        stale=config();stale['mappings']=[dict(source,sourceInstance='slow-source',maxAgeMs=700)];rt.start('stale',stale);rt.ready('stale');sc=client(stale)
        sc.call(bytes.fromhex('0400000001'),b'\x04\x02\x00\x2a');time.sleep(.85);sc.call(bytes.fromhex('0400000001'),b'\x84\x04')
        rt.wait('stale',lambda s:s.get('data',{}).get('channels',[{}])[0].get('quality')=='stale')
        rt.request('remove',id='stale');rt.request('remove',id='slow-source');sc.close();upstream.close();source_listener.close()
        passed('source age uses monotonic receipt time and returns failure for stale values')

        before=len(list(pathlib.Path('/proc/%d/fd'%rt.child.pid).iterdir()))
        many=config();many['maxConnections']=256;rt.start('many',many);rt.ready('many');peers=[client(many) for _ in range(128)]
        state=rt.wait('many',lambda s:s.get('data',{}).get('connections')==128)
        threads=int(next(s for s in pathlib.Path('/proc/%d/status'%rt.child.pid).read_text().splitlines() if s.startswith('Threads:')).split()[1]);assert threads==2,threads
        for peer in peers:peer.call(request,read(11))
        for peer in peers:peer.close()
        rt.wait('many',lambda s:s.get('data',{}).get('connections')==0);rt.request('remove',id='many')
        assert len(list(pathlib.Path('/proc/%d/fd'%rt.child.pid).iterdir()))==before
        passed('128 peers use only main/runtime threads and release all connection/listener descriptors')

        rt.request('hold_fds');waiting=client(cfg)
        def cpu():
            stat=pathlib.Path('/proc/%d/stat'%rt.child.pid).read_text().split();return (int(stat[13])+int(stat[14]))/os.sysconf('SC_CLK_TCK')
        used=cpu();time.sleep(.35);assert cpu()-used<.15,'descriptor exhaustion spun the runtime'
        rt.request('release_fds');waiting.call(request,read(123));waiting.close()
        passed('EMFILE backs off without CPU spin and recovers after descriptors become available')

        c.close();rt.request('stop',id='server');rt.start('server',cfg);rt.ready('server');fresh=client(cfg);fresh.call(request,read(11));fresh.close()
        rt.request('remove',id='server');passed('stop/restart reuses the listener safely and resets local values to configuration')
    finally:
        for c in clients:c.close()
        rt.close()
    report={'ok':True,'groups':len(results),'results':results}
    if args.json:args.json.write_text(json.dumps(report,indent=2)+'\n')
    print(json.dumps({'ok':True,'groups':len(results)}),flush=True)
if __name__=='__main__':main()
