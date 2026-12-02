"""Independent TCP/PTY device oracle for explicit Modbus writes; no field IO."""
import argparse,copy,json,os,pty,select,socket,struct,threading,time
from pathlib import Path
from test_plugin_modbus_server import Runtime,receive

ROOT=Path(__file__).resolve().parents[1]

def crc(data):
    value=65535
    for byte in data:
        value^=byte
        for _ in range(8):value=(value>>1)^0xa001 if value&1 else value>>1
    return struct.pack('<H',value)

class Device:
    def __init__(self,serial=False):
        self.serial=serial;self.stop=False;self.writes=[];self.reads=0;self.mode='normal';self.gate=None;self.write_gate=None
        self.registers=bytearray(128);self.coils=bytearray(128)
        self.registers[:10]=bytes.fromhex('000b0000000000000016')
        self.path='';self.port=None;self.slave=None;self.master=None;self.peer=None
        if serial:self.master,self.slave=pty.openpty();self.path=os.ttyname(self.slave);self.listener=None
        else:
            self.listener=socket.socket();self.listener.bind(('127.0.0.1',0));self.port=self.listener.getsockname()[1];self.listener.listen();self.listener.settimeout(.1)
        self.error=None;self.thread=threading.Thread(target=self.run,daemon=True);self.thread.start()
    def config(self,**extra):
        ch=dict(transport='serial',path=self.path,baud=115200,dataBits=8,parity='none',stopBits=1) if self.serial else dict(transport='tcp',host='127.0.0.1',port=self.port)
        config=dict(channels={'device':ch},unitId=1,pollInterval=.1,timeoutMs=350);config.update(extra);return config
    def handle(self,pdu):
        fc,address,count=struct.unpack('>BHH',pdu[:5])
        if fc in (1,2,3,4):
            self.reads+=1
            if self.gate:self.gate.wait(3)
            data=bytes(sum((bool(self.coils[address+i])<<i%8) for i in range(start,min(start+8,count))) for start in range(0,count,8)) if fc<3 else bytes(self.registers[address*2:(address+count)*2])
            return bytes([fc,len(data)])+data
        assert fc in (5,6,15,16),fc
        self.writes.append(bytes(pdu));mode=self.mode;self.mode='normal'
        if mode=='reject':return bytes([fc|128,2])
        if mode=='busy':return bytes([fc|128,6])
        if fc==5:self.coils[address]=count!=0
        elif fc==15:
            for i in range(count):self.coils[address+i]=(pdu[6+i//8]>>i%8)&1
        elif fc==6:self.registers[address*2:address*2+2]=pdu[3:5]
        else:self.registers[address*2:(address+count)*2]=pdu[6:]
        if mode=='override':self.registers[address*2:address*2+2]=struct.pack('>H',124)
        if mode=='drop':return None
        if mode=='disconnect':raise ConnectionResetError('oracle disconnect')
        if mode=='delay':
            gate=self.write_gate or self.gate;assert gate is not None;gate.wait(10)
        response=pdu[:5]
        if mode=='mismatch':response=response[:2]+bytes([response[2]^1])+response[3:]
        return response
    def run(self):
        try:
            if self.serial:
                data=b''
                while not self.stop:
                    if not select.select([self.master],[],[],.1)[0]:continue
                    data+=os.read(self.master,512)
                    while len(data)>=2:
                        size=9+data[6] if data[1] in (15,16) and len(data)>=7 else 8 if data[1] not in (15,16) else 999
                        if len(data)<size:break
                        frame,data=data[:size],data[size:];assert crc(frame[:-2])==frame[-2:],frame
                        if frame[1] in (5,6,15,16) and self.mode in ('echo_only','echo_then_reply'):
                            echo_only=self.mode=='echo_only';self.mode='normal'
                            os.write(self.master,frame[:8]);time.sleep(.01);os.write(self.master,frame[8:])
                            if echo_only:continue
                        pdu=self.handle(frame[1:-2])
                        if pdu is not None:
                            response=frame[:1]+pdu;response+=crc(response);os.write(self.master,response)
                return
            while not self.stop:
                try:peer,_=self.listener.accept()
                except socket.timeout:continue
                except OSError:
                    if self.stop:break
                    raise
                self.peer=peer;peer.settimeout(.2);data=b''
                try:
                    while not self.stop:
                        try:part=peer.recv(512)
                        except socket.timeout:continue
                        if not part:break
                        data+=part
                        while len(data)>=6:
                            size=6+struct.unpack('>H',data[4:6])[0]
                            if len(data)<size:break
                            frame,data=data[:size],data[size:];pdu=self.handle(frame[7:])
                            if pdu is not None:peer.sendall(frame[:4]+struct.pack('>HB',len(pdu)+1,frame[6])+pdu)
                except (ConnectionError,OSError):pass
                finally:peer.close();self.peer=None
        except BaseException as error:
            if not self.stop:self.error=error
    def close(self):
        self.stop=True
        if self.gate:self.gate.set()
        if self.write_gate:self.write_gate.set()
        if self.peer:
            try:self.peer.shutdown(socket.SHUT_RDWR)
            except OSError:pass
        if self.listener:self.listener.close()
        self.thread.join(4)
        if self.serial:os.close(self.master);os.close(self.slave)
        assert not self.thread.is_alive()
        assert self.error is None,self.error

def point(key,address=0,type='uint16',function=3,**extra):
    return dict(key=key,name=key,address=address,type=type,function=function,byteOrder='ABCD' if type in ('uint32','int32','float32') else 'AB',writable=True,**extra)

def start(rt,device,points,id='collector',trial=False,**config):
    return rt.request('start',id=id,plugin='write-test',version='1',native=dict(protocol='modbus-rtu' if device.serial else 'modbus-tcp',points=points),config=device.config(**config),trial=trial,tools=[dict(name='read_status'),dict(name='modbus_write')])

def ready(rt,id='collector'):
    return rt.wait(id,lambda s:s.get('data',{}).get('ok') is True and all(p.get('quality')=='good' for p in s['data']['channels']))

def write(rt,values,id='collector',expected=0):
    return rt.request('call',id=id,tool='modbus_write',arguments=dict(values=[dict(key=k,value=v) for k,v in values]),expected=expected)

def main():
    parser=argparse.ArgumentParser();parser.add_argument('--fixture',type=Path,default=ROOT/'tests/plugin_runtime_fixture');args=parser.parse_args()
    checks=[]
    def passed(s):checks.append(s);print('PASS '+s,flush=True)
    for serial in (False,True):
        device=Device(serial);old=os.environ.get('GW_PLUGIN_SERIAL_PORTS')
        if serial:os.environ['GW_PLUGIN_SERIAL_PORTS']=device.path
        rt=Runtime(args.fixture.resolve())
        try:
            points=[point('coil',function=1,type='bool'),point('coil2',address=1,function=1,type='bool'),point('word'),point('signed',address=1,type='int16',scale=.1,offset=2),point('wide',address=2,type='float32')]
            points[3]['byteOrder']='BA';points[4].update(byteOrder='DCBA',scale=2,offset=1)
            points += [dict(point('ro',address=4),writable=False),dict(point('input',function=4),writable=False),dict(point('bit',type='bool'),bit=0,writable=False)]
            start(rt,device,points,unitId=16 if serial else 1);ready(rt)
            for values,fc in [([('word',123)],6),([('wide',6)],16),([('wide',6),('signed',0),('word',99)],16),([('coil',1)],5),([('coil2',1),('coil',0)],15)]:
                result=write(rt,values);assert result['accepted'];ident=result['requestId']
                rt.wait('collector',lambda s:s.get('data',{}).get('lastWrite',{}).get('requestId')==ident and s['data']['lastWrite']['delivery']=='plc_acknowledged');state=ready(rt)
                expected_fc={5:15,6:16}.get(fc,fc) if serial else fc
                assert device.writes[-1][0]==expected_fc
                samples={p['key']:p for p in state['data']['channels']}
                for key,value in values:assert samples[key]['value']==value,(key,samples[key],value)
            assert device.writes[2][6:]==bytes.fromhex('0063ecff00002040'),device.writes[2]
            passed(('RTU FC0F/10 (including single-point writes)' if serial else 'TCP FC05/06/0F/10')+', complete 32-bit writes, byte order and inverse scaling')
            if serial:
                before=len(device.writes)
                # Unit 16, address 0 and value 0x8800 make the first eight echo bytes a valid response.
                device.mode='echo_only';ident=write(rt,[('word',0x8800)])['requestId']
                rt.wait('collector',lambda s:s['data']['lastWrite']['requestId']==ident and s['data']['lastWrite']['delivery']=='uncertain')
                assert len(device.writes)==before and next(p for p in ready(rt)['data']['channels'] if p['key']=='word')['value']==99
                device.mode='echo_then_reply';ident=write(rt,[('word',0x8800)])['requestId']
                rt.wait('collector',lambda s:s['data']['lastWrite']['requestId']==ident and s['data']['lastWrite']['delivery']=='plc_acknowledged')
                assert next(p for p in ready(rt)['data']['channels'] if p['key']=='word')['value']==0x8800
                assert len(device.writes)==before+1
                passed('RTU discards split TX echo and only confirms when the device sends a separate write response')
            before=len(device.writes)
            for values in [[('ro',1)],[('input',1)],[('bit',1)],[('word',.5)],[('word',65536)],[('word',1),('word',2)],[('word',1),('wide',3)],[('coil',2)],[('missing',0)]]:
                write(rt,values,expected=400)
            time.sleep(.15);assert len(device.writes)==before
            passed(('RTU' if serial else 'TCP')+' invalid/readonly/overlapping/discontinuous batches do not send any write')
            device.mode='override';write(rt,[('word',123)]);rt.wait('collector',lambda s:s.get('data',{}).get('lastWrite',{}).get('delivery')=='plc_acknowledged');state=ready(rt)
            assert next(p for p in state['data']['channels'] if p['key']=='word')['value']==124
            passed(('RTU' if serial else 'TCP')+' device readback replaces request values only after real reads')
            for mode,delivery in [('reject','plc_rejected'),('drop','uncertain'),('mismatch','uncertain')]:
                ready(rt);before=len(device.writes);device.mode=mode;result=write(rt,[('word',81)]);ident=result['requestId']
                state=rt.wait('collector',lambda s:s.get('data',{}).get('lastWrite',{}).get('requestId')==ident and s['data']['lastWrite']['delivery']==delivery)
                if mode=='reject':assert state['data']['lastWrite']['exceptionCode']==2
                ready(rt);time.sleep(.2);assert len(device.writes)==before+1
            passed(('RTU' if serial else 'TCP')+' rejection, lost/malformed acknowledgements and no automatic replay')
            ready(rt);device.gate=threading.Event();reads=device.reads
            deadline=time.monotonic()+2
            while device.reads==reads and time.monotonic()<deadline:time.sleep(.005)
            before=len(device.writes);write(rt,[('word',82)]);rt.request('stop',id='collector');device.gate.set();time.sleep(.2)
            assert len(device.writes)==before
            passed(('RTU' if serial else 'TCP')+' stop cancels an unsent write queued behind an in-flight read')
            if not serial:
                start(rt,device,[point('word')],pollInterval=12)
                ready(rt);device.peer.shutdown(socket.SHUT_RDWR)
                state=rt.wait('collector',lambda s:s.get('data',{}).get('ok') is False,timeout=3)
                assert state['data']['channels'][0]['quality']=='bad' and state['data']['channels'][0]['value'] is None
                passed('TCP idle disconnect invalidates the old reading before the next scheduled poll')
        finally:
            rt.close();device.close()
            if old is None:os.environ.pop('GW_PLUGIN_SERIAL_PORTS',None)
            else:os.environ['GW_PLUGIN_SERIAL_PORTS']=old
    print(json.dumps(dict(ok=True,groups=len(checks))),flush=True)

if __name__=='__main__':main()
