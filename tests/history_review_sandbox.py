"""Review sandbox for the device history UI (docs/91 §10): the real HTTP fixture
with the current web assets, a loopback Modbus TCP device and a back-filled
private history store. Never touches production instances, the gateway service,
field devices or a history volume. Everything lives under --dir.

  python3 tests/history_review_sandbox.py --port 18160 [--dir /dev/shm/gw-hist-review] [--reuse]

--reuse restarts the fixture (for new web assets) on the existing home and store.

The access token is written to <dir>/token (0600) and never printed. Write
normal / exception / silent to <dir>/device-mode to change the device at run time.
Stops on SIGTERM or Ctrl+C."""
import argparse,json,math,os,secrets,shutil,signal,socket,struct,subprocess,sys,threading,time,urllib.request
from pathlib import Path

ROOT=Path(__file__).resolve().parents[1]

def noise(t):
    h=(int(math.floor(t))*2654435761)&0xffffffff
    h^=h>>15;h=(h*2246822519)&0xffffffff;h^=h>>13
    return (h&0xffff)/32767.5-1

def wave(key,t):
    """Same formulas as tests/history_review_seed.c; t in seconds since the epoch."""
    tau=2*math.pi
    if key=='supply':return 45+6*math.sin(tau*t/86400)+1.5*math.sin(tau*t/3700)+.25*noise(t)
    if key=='return':return 39+5*math.sin(tau*(t-1800)/86400)+1.2*math.sin(tau*t/3700+.6)+.25*noise(t+7)
    if key=='ambient':return 22+4*math.sin(tau*(t-21600)/86400)+.15*noise(t+13)
    if key=='pressure':
        v=310+25*math.sin(tau*t/7200)+2*noise(t+29)
        if math.floor(t/900)%37==0 and math.fmod(t,900)<10:v+=60
        return v
    if key=='running':return 1 if math.fmod(t,5400)<4200 else 0
    return 0

POINTS=[dict(key='supply',name='进水温度',unit='℃',function=3,address=0,type='float32',byteOrder='ABCD'),
        dict(key='return',name='回水温度',unit='℃',function=3,address=2,type='float32',byteOrder='ABCD'),
        dict(key='ambient',name='环境温度',unit='℃',function=3,address=4,type='float32',byteOrder='ABCD'),
        dict(key='pressure',name='供水压力',unit='kPa',function=3,address=6,type='float32',byteOrder='ABCD'),
        dict(key='running',name='运行状态',function=3,address=8,type='bool',bit=0)]

class Device:
    """FC03 holding registers 0-7: four float32 waves, 8: status bits."""
    def __init__(self,mode_file,port=0):
        self.mode_file=mode_file;self.stop=False
        self.listener=socket.socket();self.listener.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1)
        self.listener.bind(('127.0.0.1',port));self.listener.listen();self.listener.settimeout(.2);self.port=self.listener.getsockname()[1]
        self.thread=threading.Thread(target=self.run,daemon=True);self.thread.start()
    def mode(self):
        try:return self.mode_file.read_text().strip() or 'normal'
        except OSError:return 'normal'
    def registers(self):
        t=time.time()
        regs=b''.join(struct.pack('>f',wave(k,t)) for k in ('supply','return','ambient','pressure'))
        return regs+struct.pack('>H',wave('running',t))
    def run(self):
        while not self.stop:
            try:peer,_=self.listener.accept()
            except socket.timeout:continue
            threading.Thread(target=self.serve,args=(peer,),daemon=True).start()
    def serve(self,peer):
        peer.settimeout(.5)
        with peer:
            data=b''
            while not self.stop:
                try:chunk=peer.recv(256)
                except socket.timeout:continue
                except OSError:return
                if not chunk:return
                data+=chunk
                while len(data)>=6 and len(data)>=6+struct.unpack('>H',data[4:6])[0]:
                    size=6+struct.unpack('>H',data[4:6])[0];frame,data=data[:size],data[size:]
                    unit,fc,address,count=struct.unpack('>BBHH',frame[6:12]);mode=self.mode()
                    if mode=='silent':continue
                    if mode=='exception':body=bytes((unit,fc|128,4))
                    else:
                        payload=self.registers()[address*2:(address+count)*2]
                        body=bytes((unit,fc,len(payload)))+payload
                    try:peer.sendall(frame[:4]+struct.pack('>H',len(body))+body)
                    except OSError:return

class Gateway:
    def __init__(self,home,history,port,token):
        self.port=port;self.token=token;self.process=None
        self.env=dict(os.environ,HOME=str(home),CODEX_HOME=str(home/'.codex'),GW_PLUGIN_USER_HOME=str(home),GW_PLUGIN_HOME=str(home/'gateway'),
                      GW_DEVICE_CONFIG=str(home/'device-config'),GW_DEVICE_TYPE=str(home/'device-type'),GW_UPLOAD_DIR=str(home/'uploads'),
                      GW_TOKEN=token,GW_PLUGIN_SDK=str(ROOT/'sdk'),GW_PLUGIN_URL='http://127.0.0.1:%d/api/plugins'%port,
                      GW_HISTORY_DIR=str(history),GW_HISTORY_QUOTA_MB='512',GW_TEST_CARD_THREAD='fixture')
    def start(self,fixture,log):
        self.log=open(log,'ab')
        self.process=subprocess.Popen([str(fixture),str(self.port)],env=self.env,stdout=self.log,stderr=subprocess.STDOUT)
        end=time.monotonic()+20
        while True:
            try:return self.request('/api/history/status')
            except OSError:
                if time.monotonic()>end or self.process.poll() is not None:raise SystemExit('fixture did not start, see '+str(log))
                time.sleep(.1)
    def stop(self):
        if self.process and self.process.poll() is None:
            self.process.send_signal(signal.SIGTERM)
            try:self.process.wait(timeout=30)
            except subprocess.TimeoutExpired:self.process.kill();self.process.wait()
        self.log.close()
    def request(self,path,body=None,setup=False):
        headers={'X-GW-Token':self.token}
        if body is not None:headers['Content-Type']='application/json'
        if setup:headers['X-GW-Setup']='1'
        req=urllib.request.Request('http://127.0.0.1:%d%s'%(self.port,path),data=None if body is None else json.dumps(body).encode(),headers=headers)
        with urllib.request.urlopen(req,timeout=10) as r:return json.loads(r.read() or b'null')
    def action(self,verb,**body):return self.request("/api/plugins",dict(body,action=verb),setup=True)

def wait(what,fn,seconds=30):
    end=time.monotonic()+seconds
    while time.monotonic()<end:
        value=fn()
        if value:return value
        time.sleep(.25)
    raise SystemExit('timed out waiting for '+what)

def main():
    p=argparse.ArgumentParser()
    p.add_argument('--fixture',default=str(ROOT/'tests/httpd_fixture'));p.add_argument('--seed',default=str(ROOT/'tests/history_review_seed'))
    p.add_argument('--dir',default='/dev/shm/gw-hist-review');p.add_argument('--port',type=int,default=18160);p.add_argument('--days',type=int,default=8)
    p.add_argument('--reuse',action='store_true');p.add_argument('--poll',type=float,default=5)  # seconds; 1 for the target-device benchmark
    args=p.parse_args()
    base=Path(args.dir)
    home,reference,history=base/'home',base/'reference',base/'history'
    if args.reuse:
        token=(base/'token').read_text().strip();device=Device(base/'device-mode',int((base/'device-port').read_text()))
        serve(args,base,home,history,token,device);return
    if base.exists():shutil.rmtree(base)
    for d in (home/'.codex',reference,history):d.mkdir(parents=True)
    (home/'device-type').write_text('fixture');(home/'device-config').write_text(json.dumps({'fixture':{'file-map':{}}}))
    token=secrets.token_hex(16);tf=base/'token';tf.write_text(token);os.chmod(tf,0o600)
    device=Device(base/'device-mode');(base/'device-port').write_text(str(device.port))
    # A short real run creates the instances, dataset and series specs the seed copies.
    gw=Gateway(home,reference,args.port,token);gw.start(args.fixture,base/'fixture.log')
    package=gw.action('native.save',definition=dict(id='review-heat-station',name='换热站监测',version='1.0.0',protocol='modbus-tcp',
                      description='评审用模拟设备：温度、压力与运行状态',points=POINTS))
    channel=lambda port:dict(channels={'device':dict(transport='tcp',host='127.0.0.1',port=port)},unitId=1,pollInterval=args.poll,timeoutMs=800)
    live=gw.action('instance.save',plugin=package['id'],name='1 号换热站',enabled=True,config=channel(device.port),history=True)
    gw.action('instance.save',plugin=package['id'],name='3 号泵房',enabled=True,config=channel(1),history=True)
    wait('datasets',lambda:gw.request('/api/history/datasets')['total']>=2)
    gw.stop()
    subprocess.run([args.seed,str(reference),str(history),live['id'],str(args.days)],check=True)
    shutil.rmtree(reference)
    serve(args,base,home,history,token,device)

def serve(args,base,home,history,token,device):
    gw=Gateway(home,history,args.port,token);status=gw.start(args.fixture,base/'fixture.log')
    print('sandbox ready on port %d, history %s, %s datasets'%(args.port,status.get('state'),status.get('datasets')),flush=True)
    stopping=threading.Event()
    for sig in (signal.SIGTERM,signal.SIGINT):signal.signal(sig,lambda *_:stopping.set())
    while not stopping.wait(1):
        if gw.process.poll() is not None:print('fixture exited',gw.process.returncode,flush=True);break
    gw.stop();device.stop=True

if __name__=='__main__':main()
