"""Isolated real runtime replay benchmark; ACKs delayed 100 ms, no live traffic."""
import argparse, json, os, pathlib, socket, subprocess, tempfile, threading, time
from test_plugin_mqtt_will import Fixture
from test_secure_mqtt import read_packet, packet
ROOT=pathlib.Path(__file__).resolve().parents[1]
class Broker(threading.Thread):
    def __init__(self):
        super().__init__(daemon=True); self.s=socket.socket(); self.s.bind(('127.0.0.1',0)); self.s.listen()
        self.port=self.s.getsockname()[1]; self.times=[]; self.acks=0; self.error=None; self.start()
    def run(self):
        try:
            c,_=self.s.accept(); c.setsockopt(socket.IPPROTO_TCP,socket.TCP_NODELAY,1)
            lock=threading.Lock(); pending=[]; done=threading.Event()
            def sender():
                while not done.wait(.005):
                    with lock:
                        due=[]
                        while pending and pending[0][0]<=time.monotonic(): due.append(pending.pop(0)[1])
                    if due: c.sendall(b''.join(packet(0x40,i) for i in due)); self.acks+=len(due)
            t=threading.Thread(target=sender,daemon=True); t.start()
            try:
                while True:
                    h,b=read_packet(c)
                    if h==0x10: c.sendall(b'\x20\x02\0\0')
                    elif h>>4==3:
                        off=2+int.from_bytes(b[:2],'big'); self.times.append(time.monotonic())
                        with lock: pending.append((time.monotonic()+.1,b[off:off+2]))
                    elif h==0xe0: break
                    elif h==0xc0: c.sendall(b'\xd0\0')
                    else: raise AssertionError(h)
            finally: done.set();t.join();c.close()
        except Exception as e: self.error=repr(e)
        finally: self.s.close()
def main():
    p=argparse.ArgumentParser();p.add_argument('--fixture',type=pathlib.Path,default=ROOT/'tests/plugin_runtime_fixture');args=p.parse_args()
    with tempfile.TemporaryDirectory(prefix='mqtt-replay-') as tmp:
        os.environ['GW_PLUGIN_HOME']=tmp; target=pathlib.Path(tmp)/'spool'/'bench'
        subprocess.run([str(ROOT/'tests/bench_mqtt_spool_seed'),str(target),'1000'],check=True)
        b=Broker();f=Fixture(args.fixture)
        try:
            rule=dict(key='all',model='empty-model',points=['temp'],topic='plant/${device}/data',qos=1,interval=10,template='{"temp":${temp}}')
            config=dict(transportSecurity='none',channels=dict(device=dict(transport='tcp',host='127.0.0.1',port=b.port)),keepAlive=30,timeoutMs=10000,reconnectMinMs=200,reconnectMaxMs=1000,spoolMb=8,reports=[rule])
            result=f.request('start',id='bench',plugin='bench',native=dict(protocol='mqtt-client',publications=[dict(key='manual',name='Manual',topic='manual',qos=1)]),config=config,tools=[dict(name='read_status')]);assert result['status']==0,result
            f.wait('bench',lambda s:s.get('data',{}).get('spool',{}).get('messages')==0,timeout=30)
            assert len(b.times)==1000 and b.acks==1000,(len(b.times),b.acks,b.error)
            span=b.times[-1]-b.times[0]
            print(json.dumps(dict(messages=1000,ackDelayMs=100,durationSec=round(span,3),messagesPerSec=round(999/span,2),liveTraffic=False)))
        finally:f.close();b.join(3)
if __name__=='__main__':main()
