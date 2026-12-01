"""Compile the shipped protocol source; test timers and failed first open on PTYs only."""
import fcntl,json,os,pty,select,shutil,subprocess,tempfile,time
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix='gw-tp1608-',dir=ROOT/'.build') as tmp:
    tmp=Path(tmp);pkg=tmp/'package';shutil.copytree(ROOT/'plugins/tp1608-modbus',pkg)
    env=dict(os.environ,GW_PLUGIN_HOME=str(tmp/'gateway'),GW_PLUGIN_SDK=str(ROOT/'sdk'))
    for stage in ('build','test'):
        p=subprocess.run([str(ROOT/'gw-agent'),'--plugin',stage,str(pkg)],env=env,text=True,capture_output=True,timeout=65)
        assert p.returncode==0,(stage,p.stdout,p.stderr)
    report=json.loads((pkg/'test-report.json').read_text())
    assert report['simulationPassed'] and len(report['cases'])==13
    print('PASS TP1608: 13 real Wasm simulation cases including first-open retries and fractional timers',flush=True)
    measured=[]
    for seconds in (0.1,0.5,1.5):
        master,slave=pty.openpty();serial=os.ttyname(slave)
        (tmp/'model').write_text('fixture')
        (tmp/'mapping').write_text(json.dumps({'fixture':{'file-map':{'COM1':serial}}}))
        runenv=dict(env,GW_DEVICE_TYPE=str(tmp/'model'),GW_DEVICE_CONFIG=str(tmp/'mapping'),GW_PLUGIN_SERIAL_PORTS=serial)
        proc=subprocess.Popen([str(ROOT/'tests/plugin_runtime_fixture')],env=runenv,stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True,bufsize=1)
        def request(action,**kw):
            proc.stdin.write(json.dumps(dict(action=action,**kw))+'\n');proc.stdin.flush()
            assert select.select([proc.stdout],[],[],5)[0]
            return json.loads(proc.stdout.readline())
        def receive(timeout):
            end=time.monotonic()+timeout;data=b''
            while len(data)<8:
                assert select.select([master],[],[],max(0,end-time.monotonic()))[0],'no Modbus poll'
                data+=os.read(master,8-len(data))
            assert data==bytes.fromhex('0103000000104406'),data
            return time.monotonic()
        try:
            blocked=seconds==0.5
            if blocked:fcntl.flock(slave,fcntl.LOCK_EX|fcntl.LOCK_NB)
            r=request('start',id='meter',plugin='tp1608-modbus',version='1.0.1',module=str(pkg/'module.wasm'),
                      config={'channels':{'device':{'transport':'serial','path':'COM1','baud':9600}},'stationId':1,'pollSeconds':seconds},
                      tools=[{'name':'read_channels','inputSchema':{'type':'object'}}])
            assert r['status']==0,r
            if blocked:
                assert not select.select([master],[],[],0.2)[0]
                snap=request('snapshot')['result'];assert snap[0]['connectedChannels']==0
                fcntl.flock(slave,fcntl.LOCK_UN)
            at=receive(4 if blocked else 2)
            response=bytes.fromhex('01032041c8020c00000000bfc0000042c8000044f9fccd3c23d70a406ccccdb8d1b7178e44')
            os.write(master,response[:9]);os.write(master,response[9:])
            then=receive(seconds+1)
            interval=then-at;assert seconds*0.75<=interval<=seconds+0.25,(seconds,interval)
            os.write(master,response)
            deadline=time.monotonic()+1
            while True:
                snap=request('snapshot')['result'][0]
                if snap.get('data'):break
                assert time.monotonic()<deadline;time.sleep(.02)
            assert snap['phase']=='running' and snap['connectedChannels']==1
            assert abs(snap['data']['channels'][0]-25.001)<.0001
            if blocked:assert not snap['error'],snap
            measured.append({'configuredSeconds':seconds,'measuredSeconds':round(interval,4),'initialOpenRecovery':blocked})
            assert request('remove',id='meter')['status']==0
        finally:
            proc.stdin.close();proc.wait(timeout=5);os.close(master);os.close(slave)
    print('PASS PTY real timers, split-frame decode, first-open recovery and resource cleanup: '+json.dumps(measured),flush=True)
