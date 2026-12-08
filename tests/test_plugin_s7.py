#!/usr/bin/env python3
"""Independent raw ISO-on-TCP/S7 peer; loopback only, no PLC SDK or hardware."""
import argparse,json,pathlib,socket,struct,threading,time
from test_plugin_mc import Runtime
from test_plugin_modbus_server import mapping,config as server_config,Client
ROOT=pathlib.Path(__file__).resolve().parents[1]
def point(key='value',device='DB1.DBW0',type='uint16',writable=True,**kw):
    p=dict(key=key,name=key,device=device,type=type,byteOrder='ABCD' if type in ('int32','uint32','float32') else 'AB',writable=writable);p.update(kw);return p
def definition(points=None):return dict(protocol='siemens-s7',points=points or [point()])
def config(port,poll=.1,timeout=700,**kw):return dict(rack=0,slot=1,pollInterval=poll,timeoutMs=timeout,channels={'device':dict(transport='tcp',host='127.0.0.1',port=port)},**kw)
def exact(peer,n):
    p=b''
    while len(p)<n:
        x=peer.recv(n-len(p))
        if not x:raise EOFError
        p+=x
    return p
def tpkt(data):return b'\x03\x00'+struct.pack('>H',len(data)+4)+data
def dt(pdu):return tpkt(b'\x02\xf0\x80'+pdu)
def ack(reference,function,data=b'',params=None,error=0):
    if params is None:params=bytes([function,1])
    return struct.pack('>BBHHHHH',0x32,3,0,reference,len(params),len(data),error)+params+data
class PLC:
    def __init__(self):
        self.socket=socket.socket();self.socket.bind(('127.0.0.1',0));self.port=self.socket.getsockname()[1];self.socket.listen();self.socket.settimeout(.1)
        self.stop=threading.Event();self.hold=threading.Event();self.read_held=threading.Event();self.clients=[];self.memory={};self.requests=[];self.handshakes=[];self.failures=[];self.mode='';self.read_modes={};self.handshake_mode='';self.write_mode='';self.fragment=0;self.segment=False
        self.thread=threading.Thread(target=self.run);self.thread.start()
    def put(self,address,data,area=0x84,db=1):
        for i,value in enumerate(data):self.memory[area,db,address+i]=value
    def get(self,address,n,area=0x84,db=1):return bytes(self.memory.get((area,db,address+i),0) for i in range(n))
    def run(self):
        while not self.stop.is_set():
            try:peer,_=self.socket.accept()
            except socket.timeout:continue
            except OSError:break
            worker=threading.Thread(target=self.serve,args=(peer,));self.clients.append(worker);worker.start()
        self.socket.close()
        for worker in self.clients:worker.join(timeout=4)
    def receive(self,peer):
        header=exact(peer,4);assert header[:2]==b'\x03\x00';n=int.from_bytes(header[2:],'big');assert 7<=n<=487
        return exact(peer,n-4)
    def send(self,peer,pdu,mode=''):
        fragment=self.fragment
        if self.segment:
            cut=max(1,len(pdu)//2);wire=tpkt(b'\x02\xf0\x00'+pdu[:cut])+dt(pdu[cut:])
        else:wire=dt(pdu)
        if mode=='tpkt':wire=b'\x04'+wire[1:]
        if mode=='length':wire=b'\x03\x00\xff\xff'
        if mode=='extra':wire+=wire
        if mode=='short':wire=wire[:-1]
        if mode=='cotp':wire=wire[:5]+b'\xe0'+wire[6:]
        if mode=='overflow':wire=tpkt(b'\x02\xf0\x00'+b'x'*300)+tpkt(b'\x02\xf0\x80'+b'x'*300)
        if mode=='drip':
            for part in (wire[:4],wire[4:5],wire[5:6],wire[6:7],wire[7:]):
                peer.sendall(part)
                if self.stop.wait(.3):return
        elif fragment:
            for i in range(0,len(wire),fragment):peer.sendall(wire[i:i+fragment]);time.sleep(.0003)
        else:peer.sendall(wire)
    def serve(self,peer):
        with peer:
            peer.settimeout(.2)
            try:
                connect=self.receive(peer);assert connect[:7]==bytes.fromhex('11e00000000100');assert connect[7:9]==b'\xc1\x02' and connect[11:13]==b'\xc2\x02' and connect[15:]==b'\xc0\x01\x0a'
                local,remote=struct.unpack('>H',connect[9:11])[0],struct.unpack('>H',connect[13:15])[0];self.handshakes.append(dict(local=local,remote=remote))
                cc=b'\x11\xd0\x00\x01\x00\x02\x00\xc0\x01\x0a\xc1\x02'+connect[9:11]+b'\xc2\x02'+connect[13:15]
                mode=self.handshake_mode
                if mode=='cc_ref':cc=cc[:3]+b'\x02'+cc[4:]
                if mode=='cc_tsap':cc=cc[:-1]+bytes([cc[-1]^1])
                if mode=='cc_tpdu':cc=cc[:9]+b'\x08'+cc[10:]
                peer.sendall(tpkt(cc));setup=self.receive(peer);assert setup[:3]==b'\x02\xf0\x80';job=setup[3:]
                assert len(job)==18 and job[:4]==b'\x32\x01\x00\x00' and job[6:]==bytes.fromhex('00080000f0000001000101e0')
                reference=int.from_bytes(job[4:6],'big');params=bytes.fromhex('f0000001000100f0')
                if mode=='setup_pdu':params=params[:-1]+b'\xef'
                if mode=='setup_amq':params=params[:3]+b'\x02'+params[4:]
                self.send(peer,ack(reference+(mode=='setup_ref'),0xf0,params=params,error=0x8104 if mode=='setup_error' else 0))
                last=reference
                while not self.stop.is_set():
                    try:packet=self.receive(peer)
                    except socket.timeout:continue
                    assert packet[:3]==b'\x02\xf0\x80';job=packet[3:];assert len(job)>=24 and job[0:4]==b'\x32\x01\x00\x00'
                    reference,plen,dlen=struct.unpack('>HHH',job[4:10]);assert reference and reference!=last;last=reference
                    function,items=job[10:12];spec=job[12:24];assert function in (4,5) and items==1 and plen==14 and len(job)==10+plen+dlen and spec[:3]==b'\x12\x0a\x10'
                    transport=spec[3];count,db=struct.unpack('>HH',spec[4:8]);area=spec[8];address=int.from_bytes(spec[9:12],'big');writing=function==5
                    assert transport in (1,2) and 1<=count<=128 and area in (0x81,0x82,0x83,0x84) and (area==0x84 or db==0)
                    payload=job[24:];self.requests.append(dict(command=function,area=area,db=db,address=address//8,bit=address%8,transport=transport,count=count,reference=reference,payload=payload.hex()))
                    mode=self.write_mode if writing else self.read_modes.get(address//8,self.mode)
                    if writing:
                        assert area!=0x81 and payload[0]==0 and payload[1]==(3 if transport==1 else 4) and int.from_bytes(payload[2:4],'big')==(1 if transport==1 else count*8)
                        assert len(payload)==4+(1 if transport==1 else count)
                        if mode not in ('item','header'):
                            if transport==1:
                                assert count==1 and payload[4] in (0,1);old=self.get(address//8,1,area,db)[0];mask=1<<(address%8);self.put(address//8,bytes([(old&~mask)|(payload[4]<<(address%8))]),area,db)
                            else:assert address%8==0;self.put(address//8,payload[4:],area,db)
                        data=bytes([5 if mode=='item' else 255])
                    else:
                        assert not payload and transport==2 and address%8==0
                        values=self.get(address//8,count,area,db);data=b'\xff\x04'+struct.pack('>H',8*count)+values
                        if mode=='item':data=bytes.fromhex('05000000')
                        if mode=='bits_length':data=data[:2]+struct.pack('>H',count)+data[4:]
                    if mode=='drop':break
                    if mode=='hold':
                        if not writing:self.read_held.set()
                        while not self.stop.is_set() and not self.hold.wait(.05):pass
                        if self.stop.is_set():break
                    response=ack(reference+(mode=='reference'),function,data,error=0x8104 if mode=='header' else 0)
                    if mode=='function':response=response[:12]+b'\x06'+response[13:]
                    self.send(peer,response,mode)
            except (EOFError,ConnectionError,OSError):pass
            except BaseException as e:self.failures.append(repr(e))
    def writes(self):return [p for p in self.requests if p['command']==5]
    def close(self):self.stop.set();self.hold.set();self.thread.join(timeout=5);assert not self.thread.is_alive() and not any(t.is_alive() for t in self.clients);assert not self.failures,self.failures
def main():
    ap=argparse.ArgumentParser();ap.add_argument('--fixture',type=pathlib.Path,default=ROOT/'tests/plugin_runtime_fixture');ap.add_argument('--json',type=pathlib.Path);args=ap.parse_args()
    plc=PLC();rt=Runtime(args.fixture.resolve());results=[];request_ids={}
    def passed(case):results.append(dict(case=case,ok=True));print('PASS '+case,flush=True)
    def start(id='s7',d=None,c=None,**kw):return rt.request('start',id=id,plugin='s7-test',native=d or definition(),config=c or config(plc.port),tools=[{'name':'read_status'},{'name':'s7_write'}],**kw)
    def good(id='s7'):return rt.wait(id,lambda s:s.get('data',{}).get('ok') is True)
    def call(values,expected=0,id='s7'):
        response=rt.request('call',expected=expected,id=id,tool='s7_write',arguments=dict(values=values))
        if not expected:request_ids[id]=response['requestId']
        return response
    def state(delivery,id='s7'):return rt.wait(id,lambda s:s.get('data',{}).get('lastWrite',{}).get('delivery')==delivery and s['data']['lastWrite']['requestId']==request_ids[id])
    try:
        for p in [point(device='DB0.DBW0'),point(device='DB1.DBW2097151'),point(device='DB1.DBX0.8',type='bool'),point(device='IW0'),point(device='DB1.DBB0'),point(bit=1),point(scale=0),point(writable=1),point(byteOrder='wrong')]:start('bad',definition([p]),expected=422);rt.request('remove',id='bad')
        for change in [dict(slot=32),dict(rack=8),dict(localTsap=65536),dict(remoteTsap=-1),dict(timeoutMs=499),dict(channels={'device':dict(transport='tcp',host='localhost',port=plc.port)})]:start('bad',c={**config(plc.port),**change},expected=422);rt.request('remove',id='bad')
        passed('strict absolute address/type/permission, TSAP and connection configuration validation')
        for mode in ('cc_ref','cc_tsap','cc_tpdu','setup_pdu','setup_amq','setup_ref','setup_error'):
            plc.handshake_mode=mode;start('handshake');rt.wait('handshake',lambda s:bool(s.get('error')));rt.request('remove',id='handshake')
        plc.handshake_mode='';passed('COTP references/TSAP/size and setup PDU/AMQ/reference/header errors fail before reading')
        points=[point(),point('s','DB1.DBW2','int16'),point('u32','DB1.DBD4','uint32'),point('f','DB1.DBD8','float32'),point('b','DB1.DBB12','int8'),point('bit','DB1.DBX12.0','bool'),point('m','MW2','int16',True,scale=.1,offset=2),point('q','Q0.0','bool'),point('input','IW0','uint16',False)]
        plc.put(0,struct.pack('>HhIfb',42,-123,0x12345678,2.5,-2));plc.put(2,struct.pack('>h',125),0x83,0);plc.put(0,b'\x00',0x82,0);plc.put(0,b'\x00\x63',0x81,0)
        plc.fragment=1;plc.segment=True;start(d=definition(points));s=good();rows={p['key']:p for p in s['data']['channels']};assert [rows[k]['value'] for k in ('value','s','u32','f','b','bit','m','q','input')]==[42,-123,0x12345678,2.5,-2,False,14.5,False,99]
        assert s['data']['readBatches']==4 and s['data']['negotiatedPdu']==240 and any(p['count']==13 for p in plc.requests) and all(p['quality']=='good' and p['timestampMs']>0 for p in rows.values())
        passed('independent fragmented TPKT and coalesced COTP segments, negotiation, dense plans, signed/byte/bit/float types and timestamps')
        assert plc.handshakes[-1] == dict(local=0x0100, remote=0x0301)
        start('second', c=config(plc.port, localTsap=0, remoteTsap=0))
        good('second')
        assert plc.handshakes[-1] == dict(local=0x0100, remote=0x0301)
        for instance in ('s7', 'second'):
            timestamp = good(instance)['data']['channels'][0]['timestampMs']
            rt.wait(instance, lambda s: s['data']['channels'][0]['timestampMs'] > timestamp)
        rt.request('remove', id='second')
        start('other-rack', c={**config(plc.port), 'rack': 2, 'slot': 3})
        good('other-rack')
        assert plc.handshakes[-1] == dict(local=0x0100, remote=0x0343)
        rt.request('remove', id='other-rack')
        passed('two clients poll with the same automatic data TSAP; non-default rack and slot select the requested CPU')
        before=len(plc.writes())
        for values in [[dict(key='input',value=1)],[dict(key='value',value=1),dict(key='u32',value=2)],[dict(key='value',value=1),dict(key='m',value=2)],[dict(key='value',value=1),dict(key='value',value=2)],[dict(key='value',value=1),dict(key='s',value=1e9)],[dict(key='bit',value=1),dict(key='q',value=0)]]:call(values,400)
        assert len(plc.writes())==before
        call([dict(key='u32',value=0xfedcba98),dict(key='s',value=-321),dict(key='value',value=123)]);state('plc_acknowledged');s=rt.wait('s7',lambda s:s.get('data',{}).get('channels',[{}])[0].get('value')==123);assert plc.writes()[-1]['payload']=='00040040007bfebffedcba98'
        passed('complete write preflight rejects inputs, holes, mixed areas, duplicates, overflow and multi-bit writes; contiguous values send once')
        plc.hold.clear();plc.write_mode='hold';call([dict(key='bit',value=1)]);pending=state('pending_response');aliases={p['key']:p for p in pending['data']['channels']}
        assert aliases['bit']['quality']==aliases['b']['quality']=='stale' and aliases['b']['value'] is None and aliases['b']['writeResult']=='none'
        plc.write_mode='';plc.hold.set();state('plc_acknowledged');assert plc.get(12,1)==b'\xff' and plc.writes()[-1]['transport']==1
        rt.wait('s7',lambda s:any(p['key']=='b' and p['quality']=='good' and p['value']==-1 for p in s.get('data',{}).get('channels',[])))
        call([dict(key='m',value=15.5)]);state('plc_acknowledged');assert plc.get(2,2,0x83,0)==struct.pack('>h',135)
        passed('native single-bit write preserves adjacent bits without read-modify-write; inverse engineering conversion matches peer bytes')
        plc.fragment=0;plc.segment=False
        for mode,code,kind in [('item',5,'item'),('header',0x8104,'header')]:
            plc.write_mode=mode;call([dict(key='value',value=555)]);s=state('plc_rejected');assert s['data']['lastWrite']['plcErrorCode']==code and s['data']['lastWrite']['plcErrorKind']==kind;before=len(plc.writes());plc.write_mode='';good();assert len(plc.writes())==before
        assert rt.request('call',id='s7',tool='read_status',arguments={})['lastWrite']['plcErrorCode']==0x8104
        passed('header and per-item PLC errors remain distinct after reconnect and rejected commands are never replayed')
        plc.write_mode='drop';call([dict(key='value',value=456)]);state('uncertain');before=len(plc.writes());plc.write_mode='';s=rt.wait('s7',lambda s:s.get('data',{}).get('ok') and s['data']['channels'][0]['value']==456);assert s['data']['lastWrite']['delivery']=='uncertain' and len(plc.writes())==before
        passed('lost write acknowledgement stays uncertain despite actual readback and never automatically resends')
        for mode in ('reference','function','tpkt','length','extra','short','cotp','overflow','bits_length','item','header','drip'):
            plc.mode=mode;rt.wait('s7',lambda s:bool(s.get('error')));plc.mode='';good()
        passed('wrong reference/function/length/COTP, unsolicited packets, reassembly overflow, PLC errors and slow fragments are reported and recover')
        plc.hold.clear();plc.read_held.clear();plc.mode='hold';assert plc.read_held.wait(3);before=len(plc.writes());call([dict(key='value',value=777)]);state('not_sent');assert len(plc.writes())==before
        plc.mode='';plc.hold.set();good();assert len(plc.writes())==before
        passed('a failed read cancels its queued unsent write without extending the read deadline or replaying the command')
        start('trial',d=definition(points),trial=True);rt.wait('trial',lambda s:s.get('phase')=='trial_success');call([dict(key='value',value=1)],409,id='trial');rt.request('remove',id='trial')
        start('tsap',c=config(plc.port,localTsap=0x1234,remoteTsap=0x2345));good('tsap');assert any(p['local']==0x1234 and p['remote']==0x2345 for p in plc.handshakes);rt.request('remove',id='tsap')
        passed('trial completes real handshake/read without writes; optional TSAP overrides negotiate without mutating rack/slot')
        mirror=server_config();p=mapping('mirror',area='input',writable=False);p.update(source='instance',sourceInstance='s7',sourceKey='value',maxAgeMs=500);mirror['mappings']=[p];rt.start('mirror',mirror);rt.ready('mirror');wire=Client(mirror['port'])
        try:wire.call(bytes.fromhex('0400000001'),b'\x04\x02'+struct.pack('>H',456));rt.request('stop',id='s7');wire.call(bytes.fromhex('0400000001'),b'\x84\x04')
        finally:wire.close();rt.request('remove',id='mirror');rt.request('remove',id='s7')
        passed('S7 samples feed shared Modbus mappings and stopped providers return exception 04')
        wide=[point('p%d'%i,'DB1.DBD%d'%(i*4),'float32') for i in range(32)];plc.put(0,b'\0'*128);start(d=definition(wide));good();call([dict(key='p%d'%i,value=i+.5) for i in range(32)]);state('plc_acknowledged');assert len(bytes.fromhex(plc.writes()[-1]['payload']))==132
        threads=len(list(pathlib.Path('/proc/%d/task'%rt.child.pid).iterdir()));assert threads==2;fds=len(list(pathlib.Path('/proc/%d/fd'%rt.child.pid).iterdir()));rt.request('remove',id='s7')
        for _ in range(8):start();good();rt.request('remove',id='s7')
        assert len(list(pathlib.Path('/proc/%d/fd'%rt.child.pid).iterdir()))<=fds and len(list(pathlib.Path('/proc/%d/task'%rt.child.pid).iterdir()))==threads
        start();good();plc.hold.clear();plc.write_mode='hold';before=len(plc.writes());call([dict(key='value',value=789)]);deadline=time.monotonic()+3
        while len(plc.writes())<=before:assert time.monotonic()<deadline;time.sleep(.01)
        call([dict(key='value',value=1)],409);rt.request('stop',id='s7');s=rt.wait('s7',lambda s:s.get('phase')=='stopped');assert s['data']['lastWrite']['delivery']=='uncertain';plc.hold.set();plc.write_mode='';rt.request('remove',id='s7')
        passed('maximum 32-point/128-byte frames, repeated restart, bounded descriptors/threads, one write slot and stop uncertainty')
    finally:rt.close();plc.close()
    report=dict(ok=True,groups=len(results),checks=results)
    if args.json:args.json.write_text(json.dumps(report,indent=2)+'\n')
if __name__=='__main__':main()
