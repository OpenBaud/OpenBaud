"""Will wire encoding and delivery through real C Client/Broker adapters.

Only owned runtime fixtures, temporary credentials and loopback sockets. The
subscriber uses independent Python/OpenSSL and MQTT frames, not our C Client.
"""
import argparse,base64,json,pathlib,select,socket,subprocess,tempfile,time
from test_secure_mqtt import create_ca,issue
from test_plugin_mqtt import Peer
from test_mqtt_broker import Client
from test_tls_server import context
ROOT=pathlib.Path(__file__).resolve().parents[1]
class Fixture:
    def __init__(self,binary):self.proc=subprocess.Popen([str(binary)],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
    def request(self,action,**fields):
        self.proc.stdin.write(json.dumps(dict(action=action,**fields))+'\n');self.proc.stdin.flush();assert select.select([self.proc.stdout],[],[],30)[0]
        line=self.proc.stdout.readline();assert line,(action,self.proc.poll());return json.loads(line)
    def wait(self,ident,predicate,timeout=20):
        end=time.monotonic()+timeout;last=None
        while time.monotonic()<end:
            reply=self.request('inspect',id=ident);assert reply['status']==0,reply;last=reply['result']
            if predicate(last):return last
            time.sleep(.03)
        raise AssertionError(last)
    def close(self,killed=False):
        if self.proc.poll() is None:
            if killed:self.proc.kill()
            else:self.proc.stdin.close()
        self.proc.wait(timeout=45);error=self.proc.stderr.read()
        assert self.proc.returncode==(-9 if killed else 0),(self.proc.returncode,error)
        assert 'AddressSanitizer' not in error and 'runtime error:' not in error,error
def main():
    p=argparse.ArgumentParser();p.add_argument('--fixture',type=pathlib.Path,default=ROOT/'tests/plugin_runtime_fixture');p.add_argument('--json',type=pathlib.Path);args=p.parse_args();checks=[]
    def passed(name):checks.append(dict(case=name,ok=True));print('PASS '+name,flush=True)
    definition=dict(protocol='mqtt-client',publications=[dict(key='status',name='Status',topic='fixture/status',qos=1)])
    def start(f,port,will,ident='mqtt',**options):
        config=dict(channels=dict(device=dict(transport='tcp',host='127.0.0.1',port=port)),serverName='localhost',caCertificate=ca.read_text(),clientId='gw-will-native',username='fixture-user',password='fixture-password',keepAlive=10,timeoutMs=10000,reconnectMinMs=200,reconnectMaxMs=1000,will=will)
        return f.request('start',id=ident,plugin='will-test',native=definition,config=config,tools=[dict(name='read_status'),dict(name='mqtt_publish')],**options)
    with tempfile.TemporaryDirectory(prefix='gw-native-will-') as directory:
        root=pathlib.Path(directory);ca,ca_key=create_ca(root,'WillRoot');leaf,key=issue(root,'localhost',ca,ca_key)
        for qos,encoding,payload,expected in [(0,'utf8','设备离线','设备离线'.encode()),(1,'base64','AP8=',b'\0\xff'),(1,'utf8','',b'')]:
            peer=Peer(leaf,key,will=(b'fixture/status',expected,qos,True));fixture=Fixture(args.fixture)
            try:
                will=dict(enabled=True,topic='fixture/status',payload=payload,encoding=encoding,qos=qos,retain=True)
                assert start(fixture,peer.port,will)['status']==0
                state=fixture.wait('mqtt',lambda s:s.get('data',{}).get('ok'));assert state['data']['willEnabled'] and peer.wills==[peer.will]
                if payload:
                    peer.active.shutdown(socket.SHUT_RDWR)
                    fixture.wait('mqtt',lambda s:s.get('data',{}).get('ok') and s['data']['connectionAttempts']>=2)
                    assert len(peer.wills)>=2 and all(v==peer.will for v in peer.wills)
                assert fixture.request('stop',id='mqtt')['status']==0;fixture.wait('mqtt',lambda s:s.get('phase')=='stopped')
                assert peer.graceful>=1 and not peer.publishes
                assert not any('AssertionError' in x for x in peer.errors),peer.errors
            finally:fixture.close();peer.close()
        passed('independent CONNECT parser: text/binary/empty payload, QoS0/1, retain, reconnect and normal DISCONNECT')
        broker=Fixture(args.fixture);clients=[];fixtures=[]
        try:
            with socket.socket() as temporary:temporary.bind(('127.0.0.1',0));port=temporary.getsockname()[1]
            config=dict(listenAddress='127.0.0.1',port=port,maxConnections=16,certificate=leaf.read_text(),privateKey=key.read_text(),accounts=[dict(username='fixture-user',password='fixture-password',clientPrefix='gw-',allTopics=True)])
            assert broker.request('start',id='broker',plugin='will-broker',native=dict(protocol='mqtt-broker'),config=config,tools=[dict(name='read_status')])['status']==0
            broker.wait('broker',lambda s:s.get('data',{}).get('state')=='listening')
            class Host:pass
            host=Host();host.port=port;host.ctx=context(ca);host.clients=clients
            def subscriber(name):return Client(host,'gw-'+name,user='fixture-user',password=b'fixture-password',keepalive=0)
            sub=subscriber('will-observer');sub.subscribe(('fixture/status',1))
            will=dict(enabled=True,topic='fixture/status',payload='AP8=',encoding='base64',qos=1,retain=True)
            native=Fixture(args.fixture);fixtures.append(native);assert start(native,port,will)['status']==0;native.wait('mqtt',lambda s:s.get('data',{}).get('ok'))
            native.close(killed=True);fixtures.remove(native)
            sub.message('fixture/status',b'\0\xff',qos=1)
            late=subscriber('will-late');late.subscribe(('fixture/status',1));late.message('fixture/status',b'\0\xff',qos=1,retain=True)
            passed('actual Broker emits binary retained Will after owned Client process dies; independent new subscriber receives retained value')
            native=Fixture(args.fixture);fixtures.append(native);assert start(native,port,dict(will,payload='normal-stop',encoding='utf8',retain=False))['status']==0;native.wait('mqtt',lambda s:s.get('data',{}).get('ok'))
            assert native.request('stop',id='mqtt')['status']==0;native.wait('mqtt',lambda s:s.get('phase')=='stopped');sub.none(.3)
            passed('actual Broker suppresses Will after a normal adapter stop')
            assert start(native,port,dict(will,payload='trial',encoding='utf8'),ident='trial',trial=True)['status']==0
            state=native.wait('trial',lambda s:s.get('phase')=='trial_success');assert not state['data']['willEnabled'];sub.none(.3)
            passed('connection test does not register a Will or publish business messages')
        finally:
            for f in fixtures:f.close()
            for c in clients:c.close()
            broker.close()
    result=dict(ok=True,checks=checks)
    if args.json:args.json.write_text(json.dumps(result,indent=2)+'\n',encoding='utf-8')
    print(json.dumps(dict(ok=True,groups=len(checks))))
if __name__=='__main__':main()
