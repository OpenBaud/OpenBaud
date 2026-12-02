#!/usr/bin/env python3
"""Independent RTU oracle over allow-listed PTYs. Never opens physical ports."""
import argparse,copy,json,os,pathlib,pty,select,struct,tempfile,time
from test_plugin_modbus_server import Runtime,mapping,config as tcp_config,Client,check_write_time
ROOT=pathlib.Path(__file__).resolve().parents[1]
def crc(data):
    value=65535
    for b in data:
        value^=b
        for _ in range(8):value=(value>>1)^(0xa001 if value&1 else 0)
    return value
def frame(pdu,unit=1):
    data=bytes([unit])+bytes.fromhex(pdu) if isinstance(pdu,str) else bytes([unit])+pdu
    return data+struct.pack('<H',crc(data))
class Bus:
    def __init__(self):
        self.master,self.slave=pty.openpty();self.path=os.ttyname(self.slave);os.set_blocking(self.master,False);self.next_send=0
    def quiet(self,seconds=.045):assert not select.select([self.master],[],[],seconds)[0],'unexpected RTU response'
    def send(self,data):
        # A PTY returns the full reply immediately, before its modeled UART
        # transmission finishes. Account for the reply's wire time and give
        # the instrumented owner time to observe drain; this is a functional
        # test, not a turnaround-time benchmark. Never retry a write request.
        time.sleep(max(.01,self.next_send-time.monotonic()));assert os.write(self.master,data)==len(data)
    def call(self,pdu,expected):
        time.sleep(.025);self.send(frame(pdu));out=b'';deadline=time.monotonic()+3;length=len(bytes.fromhex(expected))+3
        while len(out)<length and time.monotonic()<deadline:
            if select.select([self.master],[],[],.2)[0]:out+=os.read(self.master,512)
        assert out==frame(expected),(pdu,out.hex(),frame(expected).hex())
        self.next_send=time.monotonic()+len(out)*10/115200+.1
    def close(self):os.close(self.master);os.close(self.slave)
def main():
    ap=argparse.ArgumentParser();ap.add_argument('--fixture',type=pathlib.Path,default=ROOT/'tests/plugin_runtime_fixture');ap.add_argument('--json',type=pathlib.Path);args=ap.parse_args()
    a,b=Bus(),Bus();previous=os.environ.get('GW_PLUGIN_SERIAL_PORTS');os.environ['GW_PLUGIN_SERIAL_PORTS']=a.path+':'+b.path
    rt=Runtime(args.fixture.resolve());results=[]
    def passed(name):results.append(dict(case=name,ok=True));print('PASS '+name,flush=True)
    cfg=dict(path=a.path,baud=115200,parity='none',stopBits=1,rs485=False,unitId=1,mappings=[mapping(),mapping('ro',address=1,initial=22,writable=False),mapping('wide',address=2,type='uint32',initial=0xffffffff),mapping('coil',area='coil',initial=0),mapping('input',area='input',initial=33,writable=False),mapping('discrete',area='discrete',type='bool',initial=1,writable=False)])
    cfg['mappings'][3]['type']='bool'
    def start(id,c=cfg,expected=0,**kw):return rt.request('start',expected=expected,id=id,plugin='rtu-slave-test',native={'protocol':'modbus-rtu-slave'},config=c,tools=[{'name':'read_status'},{'name':'set_values'}],**kw)
    try:
        for key,value in [('unitId',0),('unitId',248),('baud',12345),('baud',1e99),('path',''),('parity','mark'),('stopBits',3),('rs485',1)]:
            bad=copy.deepcopy(cfg);bad[key]=value;start('bad',bad,expected=422);rt.request('remove',id='bad')
        start('slave');rt.ready('slave');time.sleep(.03);passed('validated serial config and exclusive event-driven startup')
        for p,e in [('0300000001','0302000b'),('0400000001','04020021'),('0100000001','010100'),('0200000001','020101'),('050000ff00','050000ff00'),('0f000000010100','0f00000001'),('0600000063','0600000063'),('10000200020412345678','1000020002'),('0300020002','030412345678'),('10000000020400010002','9002'),('0300000001','03020063'),('0600020001','8603'),('07','8701')]:a.call(p,e)
        passed('eight function codes, byte order, exceptions and atomic write rejection')
        a.send(frame('0600000001',2));a.quiet();a.send(frame('0600000002',255));a.quiet();broken=bytearray(frame('0600000003'));broken[-1]^=1;a.send(broken);a.quiet();a.call('0300000001','03020063')
        a.send(frame('0600000042',0));a.quiet();a.call('0300000001','03020042');a.send(frame('0300000001',0));a.quiet()
        a.send(frame('10000000020400010002',0));a.quiet();a.call('0300000001','03020042');passed('wrong units and bad CRC never write; broadcasts write silently and remain atomic')
        # Partial/overlong/concatenated/noisy frames cannot be executed.
        for data in (frame('0600000004')[:4],b'x'*300,frame('0600000005')*2,b'noise'+frame('0600000006')):
            a.send(data);a.quiet(.06);a.call('0300000001','03020042')
        wire=frame('0600000007');a.send(wire[:3]);time.sleep(.03);a.send(wire[3:]);a.quiet();a.call('0300000001','03020042');passed('incomplete, overflow, concatenated and noisy frames discard safely and resynchronise')
        start('trial',trial=True);state=rt.wait('trial',lambda s:s.get('phase')=='trial_success');assert state['data']['state']=='configuration_verified';rt.request('remove',id='trial')
        start('occupied');state=rt.wait('occupied',lambda s:s.get('phase')=='failed');assert state['error'];rt.request('remove',id='occupied');a.call('0300000001','03020042')
        master={'protocol':'modbus-rtu','points':[dict(key='v',name='v',function=3,address=0,type='uint16',byteOrder='AB')]}
        master_cfg=dict(unitId=1,pollInterval=.1,timeoutMs=200,channels={'device':dict(transport='serial',path=a.path,baud=115200,dataBits=8,parity='none',stopBits=1)})
        rt.request('start',id='master',plugin='master',native=master,config=master_cfg);rt.wait('master',lambda s:bool(s.get('error')));rt.request('remove',id='master');a.call('0300000001','03020042');passed('trial never opens port; conflicting slave and existing master cannot steal it')
        rt.set('slave',[dict(key='value',value=123),dict(key='input',value=456)]);a.call('0300000001','0302007b');a.call('0400000001','040201c8')
        rt.set('slave',[dict(key='value',value=222),dict(key='input',value=1e9)],expected=400);a.call('0300000001','0302007b');passed('typed local value updates and read-only input areas reuse common atomic model')
        provider=tcp_config();rt.start('provider',provider);rt.ready('provider')
        mirror=copy.deepcopy(cfg);mirror['path']=b.path;point=mapping('mirror',area='input',writable=False);point.update(source='instance',sourceInstance='provider',sourceKey='value',maxAgeMs=2000);mirror['mappings']=[point]
        start('mirror',mirror);rt.ready('mirror');b.call('0400000001','0402000b');rt.set('provider',[dict(key='value',value=789)]);b.call('0400000001','04020315');rt.request('stop',id='provider');b.call('0400000001','8404');rt.request('remove',id='provider');rt.request('remove',id='mirror');passed('TCP and RTU services share typed values; stopped sources produce exception 04')
        wide=copy.deepcopy(cfg);wide['path']=b.path;wide['mappings']=[mapping('word_%d'%i,address=i,initial=i) for i in range(128)]
        start('wide',wide);rt.ready('wide');b.call('030000007d','03fa'+b''.join(struct.pack('>H',i) for i in range(125)).hex())
        b.call('100000007bf6'+'ffff'*123,'100000007b');b.call('030000007d','03fa'+'ffff'*123+'007b007c')
        rt.request('remove',id='wide');passed('125-register responses, 123-register writes and escaped FF bytes fit bounded RTU buffers')
        # Release/reopen and serial fault, bounded resources and no port threads.
        before=len(list(pathlib.Path('/proc/%d/fd'%rt.child.pid).iterdir()));threads=len(list(pathlib.Path('/proc/%d/task'%rt.child.pid).iterdir()))
        rt.request('remove',id='slave')
        for _ in range(12):start('slave');rt.ready('slave');rt.request('remove',id='slave')
        after=len(list(pathlib.Path('/proc/%d/fd'%rt.child.pid).iterdir()));assert after<=before and len(list(pathlib.Path('/proc/%d/task'%rt.child.pid).iterdir()))==threads
        start('slave');rt.ready('slave');a.call('0300000001','0302000b')
        check_write_time(rt,'slave',42,lambda:a.call('060000002a','060000002a'))
        os.close(a.master);a.master=-1
        status=rt.wait('slave',lambda s:s.get('phase')=='failed')
        assert status['data']['state']=='failed' and status['data']['ok'] is False,status
        rt.request('remove',id='slave');passed('repeat stop/reopen has no fd/thread growth; RTU writes carry milliseconds and disconnect reports unhealthy')
    finally:
        rt.close()
        for bus in (a,b):
            if bus.master>=0:os.close(bus.master)
            os.close(bus.slave)
        if previous is None:os.environ.pop('GW_PLUGIN_SERIAL_PORTS',None)
        else:os.environ['GW_PLUGIN_SERIAL_PORTS']=previous
    report=dict(ok=True,groups=len(results),checks=results)
    if args.json:args.json.write_text(json.dumps(report,indent=2)+'\n')
if __name__=='__main__':main()
