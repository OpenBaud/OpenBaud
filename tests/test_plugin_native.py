"""Bundled Modbus driver against real loopback TCP and PTYs; no production IO."""
import json, os, pty, select, socket, struct, subprocess, time
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
master,slave=pty.openpty();serial=os.ttyname(slave)
env=dict(os.environ,GW_PLUGIN_SERIAL_PORTS=serial)
p=subprocess.Popen([str(ROOT/'tests/plugin_runtime_fixture')],stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True,bufsize=1,env=env)
def req(action,**kw):
    p.stdin.write(json.dumps(dict(action=action,**kw))+'\n');p.stdin.flush()
    assert select.select([p.stdout],[],[],5)[0],'worker hung'
    return json.loads(p.stdout.readline())
def point(key='value',address=0,kind='float32',fc=3,order='ABCD',**kw):
    return dict(key=key,name=key,address=address,type=kind,function=fc,byteOrder=order,**kw)
def config(tcp=None):
    channel=dict(transport='tcp',host='127.0.0.1',port=tcp) if tcp else dict(transport='serial',path=serial,baud=9600,dataBits=8,parity='none',stopBits=1)
    return dict(channels={'device':channel},unitId=1,pollInterval=.1,timeoutMs=300)
generation=0
def start(points,tcp=None,trial=True,**kw):
    global generation
    generation+=1
    definition=dict(protocol='modbus-tcp' if tcp else 'modbus-rtu',points=points)
    result=req('start',id='native',plugin='fixture',version=str(generation),native=definition,config=config(tcp),trial=trial,**kw)
    assert result['status']==0,result
def receive(fd,size):
    data=b''
    while len(data)<size:
        assert select.select([fd],[],[],3)[0],('no request',data)
        data+=fd.recv(size-len(data)) if isinstance(fd,socket.socket) else os.read(fd,size-len(data))
    return data
def checksum(b):
    c=65535
    for x in b:
        c^=x
        for _ in range(8):c=(c>>1)^0xa001 if c&1 else c>>1
    return struct.pack('<H',c)
def rtu(payload,fc=3):
    b=bytes([1,fc,len(payload)])+payload
    return b+checksum(b)
def snapshot(phase='trial_success'):
    for _ in range(100):
        states=req('snapshot')['result'];state=next((s for s in states if s['id']=='native'),{})
        if state.get('phase')==phase and state.get('version')==str(generation):return state
        time.sleep(.02)
    raise AssertionError(state)
def server():
    s=socket.socket();s.bind(('127.0.0.1',0));s.listen();s.settimeout(3);return s
try:
    # TCP merged registers, fragmented MBAP, stale transaction in same read.
    s=server();start([point(),point('signed',2,'int16',order='AB',scale=.1,offset=2),point('bit',3,'bool',order='AB',bit=4)],s.getsockname()[1])
    peer,_=s.accept();q=receive(peer,12);assert q[7:]==bytes.fromhex('0300000004'),q
    body=b'\x01\x03\x08'+struct.pack('>fhH',25.5,-20,16)
    frame=q[:2]+b'\0\0'+struct.pack('>H',len(body))+body
    peer.sendall(b'\xff\xff'+frame[2:]+frame[:4]);time.sleep(.02);peer.sendall(frame[4:])
    state=snapshot();assert [x['value'] for x in state['data']['channels']]==[25.5,0,True],state
    assert state['connectedChannels']==0
    peer.close();s.close();print('PASS TCP fragments, stale transaction, contiguous grouping, float/signed/scale/bit',flush=True)
    # Every 32-bit byte order and bool inputs, sequential RTU reuse including bad CRC.
    for order,encoded in [('ABCD','41cc0000'),('BADC','cc410000'),('CDAB','000041cc'),('DCBA','0000cc41')]:
        start([point(order=order)]);q=receive(master,8);assert q==bytes.fromhex('010300000002c40b')
        frame=rtu(bytes.fromhex(encoded));os.write(master,frame[:-1]+bytes([frame[-1]^1]));os.write(master,frame[:2]);time.sleep(.01);os.write(master,frame[2:])
        state=snapshot();assert state['data']['channels'][0]['value']==25.5,state
    for fc in (1,2,4):
        start([point(kind='bool' if fc<3 else 'uint16',fc=fc,order='AB')]);q=receive(master,8);assert q[1]==fc
        os.write(master,rtu(b'\x01' if fc<3 else b'\x12\x34',fc));state=snapshot()
        assert state['data']['channels'][0]['value']==(True if fc<3 else 4660),state
    print('PASS RTU CRC recovery, all byte orders, FC01/02/03/04, repeated port release',flush=True)
    # Invalid config rejected before any IO; exceptional numeric values are not healthy.
    for bad in [point(address=65535),point(kind='bogus'),point(fc=6),point(bit=19),point(scale=1e13)]:
        result=req('start',id='invalid',native={'protocol':'modbus-rtu','points':[bad]},config=config())
        assert result['status']==422,result
    start([point()]);receive(master,8);os.write(master,rtu(struct.pack('>f',float('nan'))));state=snapshot('trial_failed')
    assert state['data']['ok'] is False and state['data']['channels'][0]['value'] is None
    start([point()]);receive(master,8);b=b'\x01\x83\x02';os.write(master,b+checksum(b));state=snapshot('trial_failed');assert '2' in state['error']
    start([point()]);receive(master,8);state=snapshot('trial_failed');assert not state['connectedChannels'] and state['data']['ok'] is False
    print('PASS invalid definitions, NaN, Modbus exception, timeout and trial auto-release',flush=True)
    # Retrying initial connection failures and ongoing timeout recovery.
    s=server();port=s.getsockname()[1];s.close();start([point()],port,trial=False)
    time.sleep(.4);s=socket.socket();s.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1);s.bind(('127.0.0.1',port));s.listen();s.settimeout(3)
    peer,_=s.accept();q=receive(peer,12);body=b'\x01\x03\x04'+struct.pack('>f',18.25);peer.sendall(q[:2]+b'\0\0'+struct.pack('>H',len(body))+body)
    for _ in range(60):
        state=next(x for x in req('snapshot')['result'] if x['id']=='native')
        if state.get('data',{}).get('ok'):break
        time.sleep(.02)
    assert state['data']['channels'][0]['value']==18.25,state
    req('remove',id='native');peer.close();s.close()
    print('PASS initial open retry and continuous collection; one existing worker',flush=True)
finally:
    p.stdin.close();p.wait(timeout=5);os.close(master);os.close(slave)
assert p.returncode==0
