"""Real Wasm, real loopback sockets and PTY; never production serial ports."""
import json, os, pty, select, socket, subprocess, tempfile, time
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
master,slave=pty.openpty()
serial=os.ttyname(slave)
alias_master,alias_slave=pty.openpty()
alias_serial=os.ttyname(alias_slave)
metadata=tempfile.TemporaryDirectory(prefix='gw-com-runtime-')
mapping=Path(metadata.name)/'config';model=Path(metadata.name)/'model'
mapping.write_text(json.dumps({'fixture':{'file-map':{'COM2':alias_serial}}}));model.write_text('fixture')
env=dict(os.environ,GW_PLUGIN_SERIAL_PORTS=serial+':'+alias_serial,GW_DEVICE_CONFIG=str(mapping),GW_DEVICE_TYPE=str(model))
process=subprocess.Popen([str(ROOT/'tests/plugin_runtime_fixture')],stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True,env=env,bufsize=1)
def request(action,**values):
    process.stdin.write(json.dumps(dict(action=action,**values))+'\n');process.stdin.flush()
    assert select.select([process.stdout],[],[],5)[0], 'runtime hung'
    line=process.stdout.readline()
    assert line.startswith('{'), line
    return json.loads(line)
def start(name,config,module='plugin_echo.wasm'):
    result=request('start',id=name,plugin='unforeseen-protocol',version='1.0.0',config=config,
                   tools=[{'name':'read','inputSchema':{'type':'object'}}],module=str(ROOT/'tests'/module))
    assert result['status']==0,result
def receive(fd,n=8192):
    assert select.select([fd],[],[],3)[0],'no device data'
    return os.read(fd,n) if isinstance(fd,int) else fd.recv(n)
try:
    for kind in ('tcp','udp'):
        server=socket.socket(socket.AF_INET,socket.SOCK_STREAM if kind=='tcp' else socket.SOCK_DGRAM)
        server.bind(('127.0.0.1',0));server.settimeout(3)
        if kind=='tcp':server.listen(1)
        start(kind,{'channels':{'device':{'transport':kind,'host':'127.0.0.1','port':server.getsockname()[1]}}})
        if kind=='tcp':
            peer,_=server.accept();assert receive(peer)==b'hello';peer.sendall(b'custom frame');assert receive(peer)==b'CUSTOM FRAME';peer.close()
        else:
            data,address=server.recvfrom(8192);assert data==b'hello';server.sendto(b'custom frame',address);assert server.recvfrom(8192)[0]==b'CUSTOM FRAME'
        assert request('stop',id=kind)['status']==0
        server.close();print('PASS '+kind+' custom protocol',flush=True)
    start('serial',{'channels':{'device':{'transport':'serial','path':serial,'baud':9600}}})
    assert receive(master)==b'hello';os.write(master,b'serial frame');assert receive(master)==b'SERIAL FRAME'
    assert request('stop',id='serial')['status']==0
    print('PASS PTY serial protocol',flush=True)
    start('com',{'channels':{'device':{'transport':'serial','path':'COM2','baud':9600}}})
    assert receive(alias_master)==b'hello';os.write(alias_master,b'com frame');assert receive(alias_master)==b'COM FRAME'
    denied=request('start',id='same-port',plugin='unforeseen-protocol',version='1.0.0',
                   config={'channels':{'device':{'transport':'serial','path':alias_serial,'baud':9600}}},
                   tools=[],module=str(ROOT/'tests/plugin_echo.wasm'))
    assert denied['status']==422,denied
    assert request('stop',id='com')['status']==0
    denied=request('start',id='unknown-com',config={'channels':{'device':{'transport':'serial','path':'COM9','baud':9600}}},
                   module=str(ROOT/'tests/plugin_echo.wasm'))
    assert denied['status']==422,denied
    print('PASS COM alias reaches mapped PTY; raw-path ownership and unknown COM enforced',flush=True)
    start('trap',{},'plugin_trap.wasm');before=time.monotonic()
    result=request('call',id='trap',tool='read',arguments={})
    assert result['status']==422,result
    assert time.monotonic()-before<1,'fuel budget too slow'
    print('PASS infinite loop bounded; runtime still responds',flush=True)
    start('oob',{},'plugin_oob.wasm')
    assert request('call',id='oob',tool='read',arguments={})['status']==422
    before=time.monotonic()
    assert request('start',id='ctor',module=str(ROOT/'tests/plugin_constructor.wasm'))['status']==422
    assert time.monotonic()-before<1
    print('PASS memory bounds trap and unmetered constructor rejection',flush=True)
    baseline=len(list(Path('/proc/%s/fd'%process.pid).iterdir()))
    for _ in range(30):
        start('reuse',{},'plugin_trap.wasm');assert request('remove',id='reuse')['status']==0
    assert len(list(Path('/proc/%s/fd'%process.pid).iterdir()))==baseline
    print('PASS repeated load/unload reclaims file descriptors',flush=True)
    rejected=request('start',id='bad',module=str(ROOT/'tests/plugin_trap.c'))
    assert rejected['status']==422,rejected
    print('PASS malformed module rejected',flush=True)
finally:
    process.stdin.close();process.wait(timeout=5);os.close(master);os.close(slave)
    os.close(alias_master);os.close(alias_slave);metadata.cleanup()
assert process.returncode==0
