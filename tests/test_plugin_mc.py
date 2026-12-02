#!/usr/bin/env python3
"""Independent raw MC PLC oracle. Loopback only; no PLC libraries or hardware."""
import argparse,copy,json,os,pathlib,select,socket,struct,tempfile,threading,time
from test_plugin_modbus_server import Runtime as BaseRuntime,mapping,config as server_config,Client
ROOT=pathlib.Path(__file__).resolve().parents[1]
class Runtime(BaseRuntime):
    def wait(self,id,condition,timeout=10):
        deadline=time.monotonic()+timeout;last={}
        while time.monotonic()<deadline:
            last=self.request('inspect',id=id)
            if condition(last):return last
            time.sleep(.025)
        raise AssertionError((id,last))
def point(key='value',device='D100',type='uint16',writable=True,**kw):
    out=dict(key=key,name=key,device=device,type=type,byteOrder='DCBA' if type in ('uint32','int32','float32') else 'BA',writable=writable);out.update(kw);return out
def definition(points=None):return dict(protocol='melsec-mc',points=points or [point()])
def config(port,poll=.1,timeout=700):return dict(pollInterval=poll,timeoutMs=timeout,channels={'device':dict(transport='tcp',host='127.0.0.1',port=port)})
def exact(s,n):
    data=b''
    while len(data)<n:
        part=s.recv(n-len(data))
        if not part:raise EOFError()
        data+=part
    return data
class PLC:
    def __init__(self):
        self.socket=socket.socket();self.socket.bind(('127.0.0.1',0));self.port=self.socket.getsockname()[1];self.socket.listen();self.socket.settimeout(.1)
        self.stop=threading.Event();self.clients=[];self.memory={};self.requests=[];self.failures=[];self.mode='';self.read_modes={};self.fragment=0;self.write_mode='';self.hold=threading.Event();self.read_held=threading.Event()
        self.thread=threading.Thread(target=self.run);self.thread.start()
    def words(self,address,*values,code=0xa8):
        for i,v in enumerate(values):self.memory[code,address+i]=v
    def run(self):
        while not self.stop.is_set():
            try:peer,_=self.socket.accept()
            except socket.timeout:continue
            except OSError:break
            thread=threading.Thread(target=self.serve,args=(peer,));self.clients.append(thread);thread.start()
        self.socket.close()
        for thread in self.clients:thread.join(timeout=3)
    def serve(self,peer):
        with peer:
            peer.settimeout(.2)
            try:
                while not self.stop.is_set():
                    try:header=exact(peer,9)
                    except socket.timeout:continue
                    assert header[:7]==bytes.fromhex('500000ffff0300'),header.hex()
                    size=struct.unpack('<H',header[7:])[0];assert 12<=size<=140,size
                    body=exact(peer,size);monitor,command,sub=struct.unpack('<HHH',body[:6]);address=int.from_bytes(body[6:9],'little');code=body[9];count=struct.unpack('<H',body[10:12])[0]
                    assert monitor>0 and command in (0x0401,0x1401) and sub in (0,1) and 1<=count<=64
                    payload=body[12:];writing=command==0x1401;self.requests.append(dict(command=command,code=code,address=address,count=count,payload=payload.hex()))
                    mode=self.write_mode if writing else self.read_modes.get(address,self.mode);end=0xc051 if mode=='end' else 0
                    if writing:
                        assert len(payload)==((count+1)//2 if sub else count*2)
                        if not end:
                            for i in range(count):self.memory[code,address+i]=((payload[i//2]>>(0 if i%2 else 4))&15) if sub else struct.unpack_from('<H',payload,i*2)[0]
                        data=b''
                    elif sub:
                        assert not payload;data=bytearray((count+1)//2)
                        for i in range(count):data[i//2]|=int(bool(self.memory.get((code,address+i),0)))<<(0 if i%2 else 4)
                        data=bytes(data)
                    else:
                        assert not payload;data=b''.join(struct.pack('<H',self.memory.get((code,address+i),0)) for i in range(count))
                    if mode=='drop':break
                    if mode=='hold':
                        if not writing:self.read_held.set()
                        while not self.stop.is_set() and not self.hold.wait(.05):pass
                        if self.stop.is_set():break
                    if end:data=bytes.fromhex('00ffff030001040000')
                    response=bytes.fromhex('d00000ffff0300')+struct.pack('<HH',len(data)+2,end)+data
                    if mode=='route':response=response[:3]+b'\xfe'+response[4:]
                    if mode=='length':response=response[:7]+b'\xff\xff'
                    if mode=='extra':response+=response
                    if mode=='short':response=response[:9]+b'\x00\x00'+data[:-1]
                    if mode=='nibble' and sub:response=response[:11]+b'\x20'+data[1:]
                    if self.fragment:
                        for i in range(0,len(response),self.fragment):peer.sendall(response[i:i+self.fragment]);time.sleep(.0003)
                    else:peer.sendall(response)
            except (EOFError,ConnectionError,OSError):pass
            except BaseException as e:self.failures.append(repr(e))
    def writes(self):return [r for r in self.requests if r['command']==0x1401]
    def close(self):self.stop.set();self.hold.set();self.thread.join(timeout=4);assert not self.thread.is_alive();assert not self.failures,self.failures
def main():
    ap=argparse.ArgumentParser();ap.add_argument('--fixture',type=pathlib.Path,default=ROOT/'tests/plugin_runtime_fixture');ap.add_argument('--json',type=pathlib.Path);args=ap.parse_args()
    plc=PLC();rt=Runtime(args.fixture.resolve());results=[];last_requests={}
    def passed(name):results.append(dict(case=name,ok=True));print('PASS '+name,flush=True)
    def start(id='mc',d=None,c=None,**kw):return rt.request('start',id=id,plugin='mc-test',native=d or definition(),config=c or config(plc.port),tools=[{'name':'read_status'},{'name':'mc_write'}],**kw)
    def good(id='mc'):return rt.wait(id,lambda s:s.get('data',{}).get('ok') is True)
    def call(values,expected=0,id='mc'):
        result=rt.request('call',expected=expected,id=id,tool='mc_write',arguments=dict(values=values))
        if expected==0:last_requests[id]=result['requestId']
        return result
    def state(delivery,id='mc'):return rt.wait(id,lambda s:s.get('data',{}).get('lastWrite',{}).get('delivery')==delivery and s['data']['lastWrite']['requestId']==last_requests[id])
    def wait_request(predicate):
        deadline=time.monotonic()+5
        while not predicate():assert time.monotonic()<deadline;time.sleep(.01)
    try:
        for p in [point(device='D1A'),point(device='X1000000',type='bool'),point(device='M10'),point(device='D16777215',type='float32'),point(type='bool',bit=2),point(scale=0),point(scale='bad'),point(writable=1),point(byteOrder='wrong')]:
            start('invalid',definition([p]),expected=422);rt.request('remove',id='invalid')
        for change in [dict(timeoutMs=499),dict(pollInterval=float('nan')),dict(channels={'device':dict(transport='tcp',host='localhost',port=plc.port)}),dict(channels={'device':dict(transport='tcp',host='127.0.0.1',port=0)})]:
            # JSON does not permit NaN; use a finite invalid value instead.
            if 'pollInterval' in change:change['pollInterval']=0
            start('invalid',c={**config(plc.port),**change},expected=422);rt.request('remove',id='invalid')
        passed('strict device radix, bounds, type/permission and connection validation')
        points=[point(),point('signed','D101','int16'),point('wide','D102','uint32'),point('float','D104','float32'),point('flag','D106','bool',False,bit=3),point('m0','M10','bool'),point('m1','M11','bool'),point('m2','M12','bool'),point('hex','X1A','bool',False),point('scaled','W10','int16',True,scale=.1,offset=2)]
        plc.words(100,42,65535,0x5678,0x1234,*struct.unpack('<HH',struct.pack('<f',2.5)),8);plc.memory[0x90,10]=1;plc.memory[0x90,12]=1;plc.memory[0x9c,26]=1;plc.words(16,125,code=0xb4)
        plc.fragment=1;start(d=definition(points));s=good();channels={p['key']:p for p in s['data']['channels']};assert [channels[k]['value'] for k in ('value','signed','wide','float','flag','m0','m1','m2','hex','scaled')]==[42,-1,0x12345678,2.5,True,True,False,True,True,14.5]
        assert s['data']['readBatches']==4 and all(p['quality']=='good' and p['timestampMs']>0 for p in channels.values());assert any(r['address']==100 and r['count']==7 for r in plc.requests)
        passed('independent fragmented 3E oracle, dense plans, decimal/hex addresses, numeric/bit types and typed timestamps')
        before=len(plc.writes())
        for values in [[dict(key='flag',value=1)],[dict(key='value',value=1),dict(key='float',value=2)],[dict(key='value',value=1),dict(key='m0',value=0)],[dict(key='value',value=1),dict(key='value',value=2)],[dict(key='value',value=1),dict(key='signed',value=1e9)]]:call(values,expected=400)
        assert len(plc.writes())==before
        result=call([dict(key='wide',value=0xfedcba98),dict(key='signed',value=-123),dict(key='value',value=123)]);assert result['accepted'] and result['delivery']=='queued';state('plc_acknowledged');s=rt.wait('mc',lambda s:s.get('data',{}).get('channels',[{}])[0].get('value')==123)
        assert plc.writes()[-1]['payload']=='7b0085ff98badcfe' and s['data']['channels'][0]['writeResult']=='plc_acknowledged'
        passed('write preflight rejects permissions, holes, mixed areas, duplicate keys and overflow before sending; contiguous values encode once')
        call([dict(key='m2',value=0),dict(key='m0',value=1),dict(key='m1',value=1)]);state('plc_acknowledged');assert plc.writes()[-1]['payload']=='1100'
        call([dict(key='scaled',value=15.5)]);state('plc_acknowledged');assert plc.memory[0xb4,16]==135
        passed('bit nibble ordering/odd padding and inverse engineering conversion are confirmed by PLC responses')
        plc.write_mode='end';call([dict(key='value',value=555)]);s=state('plc_rejected');assert s['data']['lastWrite']['endCode']==0xc051;before=len(plc.writes());plc.write_mode='';good();assert len(plc.writes())==before
        assert rt.request('call',id='mc',tool='read_status',arguments={})['lastWrite']['endCode']==0xc051
        passed('PLC end codes remain visible after reconnect and rejected commands are never replayed')
        plc.write_mode='drop';call([dict(key='value',value=456)]);state('uncertain');before=len(plc.writes());plc.write_mode='';s=rt.wait('mc',lambda s:s.get('data',{}).get('ok') and s['data']['channels'][0]['value']==456);assert s['data']['lastWrite']['delivery']=='uncertain' and len(plc.writes())==before
        passed('lost write acknowledgement records uncertainty, obtains actual readback and never retries the command')
        plc.fragment=0
        for mode in ('route','length','extra','short','end','nibble'):
            plc.mode=mode;rt.wait('mc',lambda s:bool(s.get('error')));plc.mode='';good()
        passed('wrong route, oversized/short/unsolicited frames, PLC errors and invalid bit nibbles are reported and recover cleanly')
        start('trial',d=definition(points),trial=True);s=rt.wait('trial',lambda s:s.get('phase')=='trial_success');assert s['data']['ok'];call([dict(key='value',value=1)],expected=409,id='trial');rt.request('remove',id='trial')
        passed('trial verifies real read transactions and cannot write to the PLC')
        mirror=server_config();p=mapping('mirror',area='input',writable=False);p.update(source='instance',sourceInstance='mc',sourceKey='value',maxAgeMs=500);mirror['mappings']=[p];rt.start('mirror',mirror);rt.ready('mirror');wire=Client(mirror['port'])
        try:wire.call(bytes.fromhex('0400000001'),b'\x04\x02'+struct.pack('>H',456));rt.request('stop',id='mc');wire.call(bytes.fromhex('0400000001'),b'\x84\x04')
        finally:wire.close();rt.request('remove',id='mirror');rt.request('remove',id='mc')
        passed('MC typed samples feed the existing Modbus mapping and stopped sources return exception 04')
        wide=[point('p%d'%i,'D%d'%(i*2),'float32') for i in range(32)];plc.words(0,*([0,0]*32));start(d=definition(wide));good();call([dict(key='p%d'%i,value=i+.5) for i in range(32)]);state('plc_acknowledged');assert len(bytes.fromhex(plc.writes()[-1]['payload']))==128
        threads=len(list(pathlib.Path('/proc/%d/task'%rt.child.pid).iterdir()));assert threads==2;before=len(list(pathlib.Path('/proc/%d/fd'%rt.child.pid).iterdir()));rt.request('remove',id='mc')
        for _ in range(8):start();good();rt.request('remove',id='mc')
        assert len(list(pathlib.Path('/proc/%d/fd'%rt.child.pid).iterdir()))<=before and len(list(pathlib.Path('/proc/%d/task'%rt.child.pid).iterdir()))==threads
        passed('maximum 32-point/64-word frames and repeated restart keep file descriptors and thread counts bounded')
        start();good();plc.write_mode='hold';before=len(plc.writes());call([dict(key='value',value=789)]);wait_request(lambda:len(plc.writes())>before);call([dict(key='value',value=1)],expected=409);rt.request('stop',id='mc');s=rt.wait('mc',lambda s:s.get('phase')=='stopped');assert s['data']['lastWrite']['delivery']=='uncertain';plc.hold.set();plc.write_mode='';rt.request('remove',id='mc')
        passed('bounded write slot rejects a second command and stop preserves uncertainty for an in-flight write')
    finally:rt.close();plc.close()
    report=dict(ok=True,groups=len(results),checks=results)
    if args.json:args.json.write_text(json.dumps(report,indent=2)+'\n')
if __name__=='__main__':main()
