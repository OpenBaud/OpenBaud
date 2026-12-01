#!/usr/bin/env python3
"""Independent wire clients over Python/OpenSSL TLS, never our MQTT client.
Loopback listeners and temporary keys only. No production configuration."""
import argparse,concurrent.futures,json,pathlib,socket,ssl,struct,subprocess,tempfile,time
from test_secure_mqtt import create_ca,issue
from test_tls_server import context,exact
ROOT=pathlib.Path(__file__).resolve().parents[1]
def u16(v):return struct.pack('!H',v)
def string(v):
    if isinstance(v,str):v=v.encode()
    return u16(len(v))+v
def frame(header,data=b''):
    n=len(data);out=bytearray([header])
    while True:
        byte=n%128;n//=128;out.append(byte|(128 if n else 0))
        if not n:break
    return bytes(out)+data
class Client:
    def __init__(self,server,name,clean=True,user='test-user',password=b'test-password',keepalive=30,will=None,raw=None):
        self.server=server;raw_socket=socket.create_connection(('127.0.0.1',server.port),timeout=30)
        self.socket=server.ctx.wrap_socket(raw_socket,server_hostname='localhost') if server.ctx else raw_socket;self.socket.settimeout(10)
        server.clients.append(self);flags=2 if clean else 0;payload=string(name)
        if will:
            topic,body,qos,retain=will;flags|=4|(qos<<3)|(retain<<5);payload+=string(topic)+string(body)
        if user is not None:flags|=128;payload+=string(user)
        if password is not None:flags|=64;payload+=string(password)
        self.socket.sendall(raw or frame(0x10,b'\0\x04MQTT\x04'+bytes([flags])+u16(keepalive)+payload))
        self.connack=self.receive();assert self.connack[0]==0x20,self.connack
    def send(self,header,data=b''):self.socket.sendall(frame(header,data))
    def receive(self):
        head=exact(self.socket,1)[0];n=0;mult=1
        for _ in range(4):
            byte=exact(self.socket,1)[0];n+=(byte&127)*mult
            if not byte&128:break
            mult*=128
        else:raise AssertionError('invalid remaining length')
        return head,exact(self.socket,n)
    def expect(self,head,data):
        result=self.receive();assert result==(head,data),(result,(head,data));return result
    def none(self,timeout=.15):
        self.socket.settimeout(timeout)
        try:
            value=self.socket.recv(1);raise AssertionError(('unexpected packet or closed connection',value))
        except socket.timeout:pass
        finally:self.socket.settimeout(10)
    def closed(self):
        self.socket.settimeout(8)
        try:assert not self.socket.recv(1),'expected closed connection'
        except (ConnectionResetError,ssl.SSLError):pass
        finally:self.socket.close()
    def close(self,graceful=True):
        if self.socket.fileno()<0:return
        try:
            if graceful:
                self.send(0xe0)
                if isinstance(self.socket,ssl.SSLSocket):plain=self.socket.unwrap();plain.close()
                else:self.socket.close()
            else:self.socket.close()
        except (OSError,ssl.SSLError):self.socket.close()
    def subscribe(self,*filters,id=1):
        self.send(0x82,u16(id)+b''.join(string(f)+bytes([q]) for f,q in filters));self.expect(0x90,u16(id)+bytes(q for _,q in filters))
    def publish(self,topic,payload=b'',qos=0,retain=False,id=1,dup=False,finish=True):
        self.send(0x30|(qos<<1)|int(retain)|(8 if dup else 0),string(topic)+(u16(id) if qos else b'')+payload)
        if qos==1:self.expect(0x40,u16(id))
        if qos==2:
            self.expect(0x50,u16(id))
            if finish:self.send(0x62,u16(id));self.expect(0x70,u16(id))
    def message(self,topic,payload,qos=0,retain=False,dup=False,ack=True):
        head,data=self.receive();assert head==0x30|(qos<<1)|int(retain)|(8 if dup else 0),(head,qos,retain,dup)
        n=int.from_bytes(data[:2],'big');assert data[2:2+n]==topic.encode(),data
        offset=2+n;id=0
        if qos:id=int.from_bytes(data[offset:offset+2],'big');assert id;offset+=2
        assert data[offset:]==payload,(data[offset:],payload)
        if ack and qos==1:self.send(0x40,u16(id))
        if ack and qos==2:self.send(0x50,u16(id));self.expect(0x62,u16(id));self.send(0x70,u16(id))
        return id
class Server:
    def __init__(self,probe,leaf,key,ca,mode=None):
        command=[str(probe),str(leaf),str(key)]+([mode] if mode else [])
        self.proc=subprocess.Popen(command,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True);self.clients=[]
        line=self.proc.stdout.readline();assert line,(self.proc.returncode,self.proc.stderr.read());self.port=json.loads(line)['port'];self.ctx=context(ca)
    def close(self):
        for c in self.clients:c.close()
        out,err=self.proc.communicate(input='stop\n',timeout=60);assert self.proc.returncode==0,(self.proc.returncode,err)
        assert 'ERROR: AddressSanitizer' not in err and 'runtime error:' not in err,err
        report=json.loads(out.strip());assert report['connections']==0 and report['inbound_qos2']==0,report
        assert report['will_dropped']==0,report;return report
def main():
    parser=argparse.ArgumentParser();parser.add_argument('--probe',type=pathlib.Path,default=ROOT/'tools/mqtt_broker_probe');parser.add_argument('--json',type=pathlib.Path);args=parser.parse_args();results=[]
    def passed(name,**kw):results.append({'case':name,'passed':True,**kw});print('PASS '+name,flush=True)
    with tempfile.TemporaryDirectory(prefix='gw-mqtt-broker-') as directory:
        root=pathlib.Path(directory);ca,ca_key=create_ca(root,'ca');leaf,key=issue(root,'broker',ca,ca_key,san='DNS:localhost,IP:127.0.0.1')
        s=Server(args.probe,leaf,key,ca)
        try:
            pub=Client(s,'publisher');assert pub.connack==(0x20,b'\0\0');pub.send(0xc0);pub.expect(0xd0,b'');passed('TLS, authenticated CONNECT and PING')
            bad=Client(s,'bad',password=b'wrong');assert bad.connack==(0x20,b'\0\4');bad.closed();passed('wrong password refused before creating session')
            sub=Client(s,'subscriber');sub.subscribe(('factory/value',0));pub.publish('factory/value',bytes(range(256)));sub.message('factory/value',bytes(range(256)));passed('exact topic and binary QoS0 payload')
            sub.subscribe(('factory/+',1),('factory/#',2),id=2);pub.publish('factory/value',b'overlap',qos=2,id=9);sub.message('factory/value',b'overlap',qos=2);sub.none();passed('overlap collapses to maximum subscription QoS, full QoS2 both directions')
            pub.publish('factory',b'parent',qos=1,id=10);sub.message('factory',b'parent',qos=1);pub.publish('factory/',b'empty');sub.message('factory/',b'empty');passed('multi-level wildcard matches parent, single level matches empty level')
            sub.send(0xa2,u16(3)+string('factory/#')+string('factory/+'));sub.expect(0xb0,u16(3));pub.publish('factory/other',b'gone');sub.none();passed('UNSUBSCRIBE removes routes and returns UNSUBACK')
            wild=Client(s,'wild');wild.subscribe(('#',0));pub.publish('$SYS/status',b'system');wild.none();wild.subscribe(('$SYS/+',0),id=2);pub.publish('$SYS/status',b'system');wild.message('$SYS/status',b'system');wild.close();passed('root wildcards exclude dollar topics; explicit dollar filter works')
            pub.publish('retained/value',b'latest',qos=1,retain=True,id=11);ret=Client(s,'retained');ret.subscribe(('retained/#',2));ret.message('retained/value',b'latest',qos=1,retain=True)
            pub.publish('retained/value',b'',qos=1,retain=True,id=12);ret.message('retained/value',b'',qos=1);ret.close();ret=Client(s,'retained2');ret.subscribe(('retained/#',2));ret.none();ret.close();passed('retained replay flag and zero-length retained deletion')
            limited=Client(s,'limited',user='limited');limited.subscribe(('#',1));pub.publish('denied/value',b'secret',qos=1,id=13);limited.none();pub.publish('allowed/value',b'public',qos=1,id=14);limited.message('allowed/value',b'public',qos=1)
            limited.send(0x32,string('denied/write')+u16(15)+b'forbidden');limited.closed();passed('receive ACL applies to broad filters; denied publish disconnects without ACK')
            denied_will=Client(s,'denied-will',user='limited',will=('denied/will',b'no',1,False));assert denied_will.connack==(0x20,b'\0\5');denied_will.closed();passed('unauthorized Will rejected at CONNECT')
            observer=Client(s,'will-observer');observer.subscribe(('will/#',2));victim=Client(s,'victim',will=('will/lost',b'gone',2,True));victim.close(False);observer.message('will/lost',b'gone',qos=2);victim=Client(s,'victim2',will=('will/graceful',b'bad',1,False));victim.close();observer.none();observer.close();passed('abrupt disconnect emits QoS2 retained Will; DISCONNECT suppresses Will')
            persistent=Client(s,'persistent',clean=False);persistent.subscribe(('offline/#',2));persistent.close();pub.publish('offline/value',b'saved',qos=2,id=16);persistent=Client(s,'persistent',clean=False);assert persistent.connack==(0x20,b'\1\0');persistent.message('offline/value',b'saved',qos=2);persistent.close();passed('persistent subscriptions and offline QoS2 survive reconnect')
            persistent=Client(s,'persistent',clean=True);assert persistent.connack==(0x20,b'\0\0');pub.publish('offline/value',b'reset');persistent.none();persistent.close();passed('clean session discards earlier subscription and session state')
            q2=Client(s,'qos2-source',clean=False);watch=Client(s,'qos2-watch');watch.subscribe(('exactly/once',2));q2.publish('exactly/once',b'payload',qos=2,id=41,finish=False);watch.none();q2.publish('exactly/once',b'payload',qos=2,id=41,dup=True,finish=False);watch.none();q2.close(False)
            q2=Client(s,'qos2-source',clean=False);assert q2.connack==(0x20,b'\1\0');q2.send(0x62,u16(41));q2.expect(0x70,u16(41));watch.message('exactly/once',b'payload',qos=2);q2.send(0x62,u16(41));q2.expect(0x70,u16(41));watch.none();q2.close();watch.close();passed('inbound QoS2 duplicate PUBLISH and PUBREL, reconnect between PUBREC/PUBREL')
            replay=Client(s,'qos1-replay',clean=False);replay.subscribe(('replay/one',1));pub.publish('replay/one',b'one',qos=1,id=42);saved=replay.message('replay/one',b'one',qos=1,ack=False);replay.close(False)
            replay=Client(s,'qos1-replay',clean=False);assert replay.connack[1]==b'\1\0';assert replay.message('replay/one',b'one',qos=1,dup=True)==saved;replay.close();passed('outbound QoS1 replays same packet ID with DUP after reconnect')
            replay=Client(s,'qos2-replay',clean=False);replay.subscribe(('replay/two',2));pub.publish('replay/two',b'two',qos=2,id=43);saved=replay.message('replay/two',b'two',qos=2,ack=False);replay.send(0x50,u16(saved));replay.expect(0x62,u16(saved));replay.send(0x50,u16(saved));replay.expect(0x62,u16(saved));replay.close(False)
            replay=Client(s,'qos2-replay',clean=False);replay.expect(0x62,u16(saved));replay.send(0x70,u16(saved));replay.none();replay.close();passed('outbound QoS2 duplicate PUBREC and reconnect replay of PUBREL')
            old=Client(s,'takeover',will=('takeover/will',b'old',1,False));new=Client(s,'takeover');old.closed();new.send(0xc0);new.expect(0xd0,b'');new.close();passed('authenticated duplicate client ID replaces old transport safely')
            protected=Client(s,'protected',clean=False);intruder=Client(s,'protected',user='limited');assert intruder.connack[1]==b'\0\5';intruder.closed();protected.send(0xc0);protected.expect(0xd0,b'');protected.close();passed('different account cannot take over an existing client ID')
            timeout=Client(s,'keepalive',keepalive=1,will=('timeout/will',b'timeout',0,False));time.sleep(1.7);timeout.closed();passed('keepalive expires at 1.5 times the negotiated interval')
            broken=Client(s,'bad-flags');broken.socket.sendall(b'\xc1\0');broken.closed();broken=Client(s,'bad-length');broken.socket.sendall(b'\xc0\x80\0');broken.closed();passed('reserved fixed-header bits and noncanonical length refused')
            broken=Client(s,'bad-filter');broken.send(0x82,u16(1)+string('a/#/b')+b'\0');broken.closed();broken=Client(s,'bad-id');broken.send(0x32,string('invalid/id')+u16(0)+b'x');broken.closed();passed('invalid topic filter and zero packet identifier refused')
            broken=Client(s,'duplicate-connect');broken.send(0x10,b'\0\x04MQTT\x04\x02\0\x1e'+string('again'));broken.closed();passed('second CONNECT on one transport refused')
            fragment=Client(s,'fragmented');fragment.subscribe(('fragment/value',0));packet=frame(0x30,string('fragment/value')+b'fragmented')
            for byte in packet:pub.socket.sendall(bytes([byte]))
            fragment.message('fragment/value',b'fragmented');fragment.close();passed('one-byte fragmented MQTT packet parsing')
            burst=Client(s,'burst-consumer');burst.subscribe(('burst/#',1))
            payloads=[bytes([i])+b'x'*8191 for i in range(16)]
            pub.socket.sendall(b''.join(frame(0x32,string('burst/value')+u16(600+i)+payload) for i,payload in enumerate(payloads)))
            for i in range(16):pub.expect(0x40,u16(600+i))
            for payload in payloads:burst.message('burst/value',payload,qos=1)
            burst.close();passed('128 KiB pipelined publish burst pauses transport reads and resumes across partial large packets')
            burst=Client(s,'burst-eof-consumer');burst.subscribe(('burst/#',0))
            ending=Client(s,'burst-eof-source',will=('burst/will',b'wrong-will',0,False))
            ending.socket.sendall(b''.join(frame(0x30,string('burst/value')+payload) for payload in payloads)+frame(0xe0));ending.close(False)
            for payload in payloads:burst.message('burst/value',payload)
            burst.none(.25);burst.close();passed('TCP EOF behind a large encrypted burst drains through DISCONNECT without a false Will')
            # Retained replay larger than an outgoing inflight window must make
            # progress while PUBACK packets arrive on the same connection.
            for i in range(40):pub.publish('bulk/%d'%i,b'snapshot',qos=1,retain=True,id=100+i)
            bulk=Client(s,'bulk');bulk.subscribe(('bulk/#',1));seen=set()
            for _ in range(40):
                h,data=bulk.receive();assert h==0x33;n=int.from_bytes(data[:2],'big');seen.add(data[2:2+n]);packetid=int.from_bytes(data[2+n:4+n],'big');bulk.send(0x40,u16(packetid));assert data[4+n:]==b'snapshot'
            assert len(seen)==40;bulk.close();passed('retained replay progresses across the inflight window')
            def make_client(i):
                c=Client(s,'parallel-%d'%i);c.subscribe(('parallel/%d'%i,1));return c
            with concurrent.futures.ThreadPoolExecutor(max_workers=24) as pool:clients=list(pool.map(make_client,range(24)))
            threads=[line for line in pathlib.Path('/proc/%d/status'%s.proc.pid).read_text().splitlines() if line.startswith('Threads:')];assert int(threads[0].split()[1])==3
            start=time.monotonic()
            for i,c in enumerate(clients):pub.publish('parallel/%d'%i,b'one-to-one',qos=1,id=200+i);c.message('parallel/%d'%i,b'one-to-one',qos=1)
            elapsed=time.monotonic()-start
            for c in clients:c.close()
            passed('24 TLS clients share 3 threads and indexed independent routes',seconds=round(elapsed,3))
        finally:report=s.close()
        passed('loopback Broker shutdown, ownership counters and bounded queues',stats=report)
        s=Server(args.probe,leaf,key,ca,'small')
        try:
            slow=Client(s,'slow',clean=False);slow.subscribe(('pressure/value',1));slow.close();publisher=Client(s,'pressure-source')
            publisher.publish('pressure/value',b'one',qos=1,id=1);publisher.publish('pressure/value',b'two',qos=1,id=2)
            publisher.send(0x32,string('pressure/value')+u16(3)+b'three');publisher.none(.25)
            slow=Client(s,'slow',clean=False);slow.message('pressure/value',b'one',qos=1);slow.message('pressure/value',b'two',qos=1);publisher.expect(0x40,u16(3));slow.message('pressure/value',b'three',qos=1);slow.close();publisher.close();passed('full offline queue defers PUBACK and commits after consumer drains')
            # Exhaust the queue again and verify no ACK slips out on timeout.
            slow=Client(s,'slow-timeout',clean=False);slow.subscribe(('pressure/timeout',1));slow.close();publisher=Client(s,'pressure-timeout');publisher.publish('pressure/timeout',b'one',qos=1,id=1);publisher.publish('pressure/timeout',b'two',qos=1,id=2)
            publisher.send(0x32,string('pressure/timeout')+u16(3)+b'not-accepted');publisher.closed();passed('publisher quota timeout closes without acknowledging a dropped message')
        finally:small=s.close()
        report={'ok':True,'cases':len(results),'results':results,'normal_stats':report,'small_queue_stats':small}
        if args.json:args.json.write_text(json.dumps(report,indent=2)+'\n',encoding='utf-8')
        print(json.dumps({'ok':True,'cases':len(results)}),flush=True)
if __name__=='__main__':main()
