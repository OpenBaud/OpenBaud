"""Graceful stop with pending PUBACKs, using independent plaintext/TLS peers."""
import argparse, pathlib, socket, ssl, tempfile, threading, time
from test_plugin_mqtt_will import Fixture
from test_secure_mqtt import create_ca, issue, packet, read_packet

class Peer(threading.Thread):
    def __init__(self, context, delay):
        super().__init__(daemon=True)
        self.context, self.delay = context, delay
        self.listener = socket.socket()
        self.listener.bind(('127.0.0.1', 0)); self.listener.listen()
        self.port = self.listener.getsockname()[1]
        self.published = threading.Event(); self.closed = threading.Event()
        self.graceful = 0; self.disconnected_at = None; self.acknowledged_at = None; self.ack_timer = None; self.error = None; self.active = None
        self.start()
    def run(self):
        try:
            conn, _ = self.listener.accept(); conn.settimeout(8)
            self.active = self.context.wrap_socket(conn, server_side=True) if self.context else conn
            conn = self.active
            h, body = read_packet(conn); assert h == 0x10 and body[7] & 4
            conn.sendall(b'\x20\x02\x00\x00')
            while True:
                h, body = read_packet(conn)
                if h >> 4 == 3:
                    off = 2 + int.from_bytes(body[:2], 'big'); ident = body[off:off+2]
                    self.published.set()
                    if self.delay is not None:
                        def acknowledge():
                            try:
                                self.acknowledged_at = time.monotonic()
                                conn.sendall(packet(0x40, ident))
                            except OSError as error: self.error = repr(error)
                        self.ack_timer = threading.Timer(self.delay, acknowledge)
                        self.ack_timer.daemon = True; self.ack_timer.start()
                elif h == 0xe0:
                    self.disconnected_at = time.monotonic()
                    self.graceful += 1
                    if self.context: conn.unwrap().close()
                    break
                elif h == 0xc0: conn.sendall(b'\xd0\x00')
                else: raise AssertionError(h)
        except Exception as error: self.error = repr(error)
        finally:
            if self.ack_timer: self.ack_timer.cancel()
            if self.active: self.active.close()
            self.closed.set()
    def close(self):
        self.listener.close()
        if self.active: self.active.close()

def main():
    p=argparse.ArgumentParser(); p.add_argument('--fixture',type=pathlib.Path,default=pathlib.Path(__file__).resolve().parent/'plugin_runtime_fixture'); a=p.parse_args()
    with tempfile.TemporaryDirectory(prefix='mqtt-drain-') as tmp:
        ca, key = create_ca(pathlib.Path(tmp),'DrainRoot'); leaf, private = issue(pathlib.Path(tmp),'localhost',ca,key)
        ctx=ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); ctx.minimum_version=ctx.maximum_version=ssl.TLSVersion.TLSv1_2
        ctx.set_ciphers('ECDHE-RSA-AES128-GCM-SHA256'); ctx.load_cert_chain(leaf,private)
        for secure in (False, True):
            for delay in (.35, None):
                for action in ('stop','remove','start','start_batch','shutdown'):
                    peer=Peer(ctx if secure else None,delay); f=Fixture(a.fixture)
                    config=dict(channels=dict(device=dict(transport='tcp',host='127.0.0.1',port=peer.port)),transportSecurity='tls' if secure else 'none',
                        serverName='localhost',caCertificate=ca.read_text(),clientId='drain',keepAlive=10,timeoutMs=1000,reconnectMinMs=200,reconnectMaxMs=1000,
                        will=dict(enabled=True,topic='offline',payload='abnormal',encoding='utf8',qos=1,retain=False))
                    fields=dict(id='drain',plugin='drain',native=dict(protocol='mqtt-client',publications=[dict(key='out',name='Data',topic='data',qos=1)]),config=config,tools=[dict(name='mqtt_publish')])
                    try:
                        reply=f.request('start',**fields); assert reply['status']==0,reply
                        f.wait('drain',lambda s:s.get('data',{}).get('ok'))
                        assert f.request('call',id='drain',tool='mqtt_publish',arguments=dict(key='out',payload='pending'))['status']==0
                        assert peer.published.wait(3)
                        began=time.monotonic()
                        if action=='shutdown': f.close()
                        elif action=='start': assert f.request('start',**fields)['status']==0
                        elif action=='start_batch':
                            reply=f.request('start_batch',items=[fields]); assert reply['status']==0,reply
                            assert reply['result']['results'][0]['status']==0,reply
                        else: assert f.request(action,id='drain')['status']==0
                        assert peer.closed.wait(4) and peer.graceful==1,(secure,delay,action,peer.error)
                        # Process exit may include sanitizer leak scanning; measure the wire event.
                        elapsed=peer.disconnected_at-began
                        if delay is not None:
                            assert peer.acknowledged_at is not None and peer.disconnected_at>=peer.acknowledged_at,(secure,action,'DISCONNECT before PUBACK')
                        assert (.2 if delay else 1.8) <= elapsed < 3.5,elapsed
                        print('PASS',secure,delay,action,round(elapsed,3),flush=True)
                    finally: f.close(); peer.close()
if __name__=='__main__': main()
