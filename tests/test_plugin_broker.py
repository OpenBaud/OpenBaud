#!/usr/bin/env python3
"""Native adapter, owner-thread lifecycle and concurrent client interoperability.
Uses only a private JSON-lines runtime fixture and temporary loopback identities."""
import argparse,json,pathlib,select,socket,ssl,subprocess,tempfile,time
from test_secure_mqtt import create_ca,issue
from test_mqtt_broker import Client
from test_tls_server import context
ROOT=pathlib.Path(__file__).resolve().parents[1]
def main():
    parser=argparse.ArgumentParser();parser.add_argument('--fixture',type=pathlib.Path,default=ROOT/'tests/plugin_runtime_fixture');parser.add_argument('--json',type=pathlib.Path);args=parser.parse_args();results=[]
    child=subprocess.Popen([str(args.fixture)],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
    def request(action,**data):
        child.stdin.write(json.dumps(dict(action=action,**data))+'\n');child.stdin.flush();assert select.select([child.stdout],[],[],30)[0],'runtime owner unresponsive'
        line=child.stdout.readline();assert line,(action,child.poll());return json.loads(line)
    def wait(id,condition,timeout=15):
        until=time.monotonic()+timeout;state={}
        while time.monotonic()<until:
            reply=request('inspect',id=id);assert reply['status']==0,reply;state=reply['result']
            if condition(state):return state
            time.sleep(.03)
        raise AssertionError(state)
    def passed(name):results.append({'case':name,'passed':True});print('PASS '+name,flush=True)
    clients=[]
    try:
        with tempfile.TemporaryDirectory(prefix='gw-native-broker-') as directory:
            root=pathlib.Path(directory);ca,ca_key=create_ca(root,'root');leaf,key=issue(root,'broker',ca,ca_key,san='DNS:localhost,IP:127.0.0.1')
            with socket.socket() as temp:temp.bind(('127.0.0.1',0));port=temp.getsockname()[1]
            cfg={'listenAddress':'127.0.0.1','port':port,'maxConnections':64,'certificate':leaf.read_text(),'privateKey':key.read_text(),
                'accounts':[{'username':'test-user','password':'test-password','clientPrefix':'device-','publishPrefix':'line/','subscribePrefix':'line/','allTopics':False}]}
            definition={'protocol':'mqtt-broker'}
            def start(id='broker',config=None,**kw):return request('start',id=id,plugin='broker-test',version='1.0.0',native=definition,config=config or cfg,tools=[{'name':'read_status'}],**kw)
            assert start()['status']==0;state=wait('broker',lambda s:s.get('data',{}).get('state')=='listening');assert state['connectedChannels']==0
            class Host:pass
            host=Host();host.port=port;host.ctx=context(ca);host.clients=clients
            sub=Client(host,'device-sub');sub.subscribe(('line/#',2));pub=Client(host,'device-pub');pub.publish('line/value',b'\0\xffnative',qos=2);sub.message('line/value',b'\0\xffnative',qos=2)
            state=wait('broker',lambda s:s.get('data',{}).get('published',0)>=1);assert state['data']['connections']==2 and state['data']['tlsRequired']
            assert 'test-password' not in json.dumps(state) and 'PRIVATE KEY' not in json.dumps(state);assert state['connectedChannels']==0
            threads=[line for line in pathlib.Path('/proc/%d/status'%child.pid).read_text().splitlines() if line.startswith('Threads:')];assert int(threads[0].split()[1])==5
            passed('native Broker owns its event domain plus 2 workers; TLS/QoS2 and typed status work outside fixed channels')
            with socket.socket() as temporary:temporary.bind(('127.0.0.1',0));other_port=temporary.getsockname()[1]
            for _ in range(4):
                assert start('other',config={**cfg,'port':other_port})['status']==0
                failed=wait('other',lambda s:s.get('phase')=='failed');assert failed.get('error') and failed['data']['state']=='failed',failed
                assert failed['error']==failed['data']['error'],failed
                request('remove',id='other');pub.send(0xc0);pub.expect(0xd0,b'')
            passed('one active Broker domain is enforced; repeated failures keep coherent state/reason and the first service available')
            bad=Client(host,'wrong-prefix');assert bad.connack[1]==b'\0\4';bad.closed();pub.send(0x82,b'\0\x01\0\x01#\x01');pub.expect(0x90,b'\0\x01\x80');passed('native account client ID scope and subscription scope enforced')
            assert start('trial',trial=True)['status']==0;trial=wait('trial',lambda s:s.get('phase')=='trial_success');assert trial['data']['state']=='configuration_verified'
            pub.send(0xc0);pub.expect(0xd0,b'');request('remove',id='trial');passed('certificate/configuration trial never binds a port or disrupts the running Broker')
            bad={**cfg,'privateKey':ca_key.read_text()};assert start('invalid',bad)['status']==422;assert start('invalid',{**cfg,'accounts':[{**cfg['accounts'][0],'password':'short'}]})['status']==422
            pub.send(0xc0);pub.expect(0xd0,b'');passed('mismatched identity and invalid accounts refused before opening sockets')
            # A native MQTT Client keeps using the established runtime owner
            # and shared client workers while Broker traffic has its own owner.
            client_def={'protocol':'mqtt-client','subscriptions':[{'key':'rx','name':'Receive','topic':'line/input','qos':1}],'publications':[{'key':'tx','name':'Send','topic':'line/output','qos':1}]}
            client_cfg={'channels':{'device':{'transport':'tcp','host':'127.0.0.1','port':port}},'serverName':'localhost','caCertificate':ca.read_text(),'clientId':'device-native','username':'test-user','password':'test-password',
                'keepAlive':10,'timeoutMs':10000,'reconnectMinMs':200,'reconnectMaxMs':1000}
            assert request('start',id='client',plugin='client-test',version='1.0.0',native=client_def,config=client_cfg,tools=[{'name':'mqtt_publish'},{'name':'read_status'}])['status']==0
            wait('client',lambda s:s.get('data',{}).get('ok'));pub.publish('line/input',b'from-independent-client',qos=1)
            sub.message('line/input',b'from-independent-client',qos=1)
            client=wait('client',lambda s:s.get('data',{}).get('message',{}).get('topic')=='line/input');assert client['data']['tlsAuthenticated']
            assert request('call',id='client',tool='mqtt_publish',arguments={'key':'tx','payload':'from-native-client'})['status']==0;sub.message('line/output',b'from-native-client',qos=1)
            wait('client',lambda s:s.get('data',{}).get('lastPublish',{}).get('acknowledged'));request('remove',id='client');passed('native MQTT Client and Broker interoperate while independent TLS clients exchange messages')
            pub.close();sub.close();assert request('stop',id='broker')['status']==0;wait('broker',lambda s:s.get('phase')=='stopped');request('remove',id='broker')
            with socket.socket() as probe:probe.settimeout(.5);assert probe.connect_ex(('127.0.0.1',port))!=0
            passed('asynchronous stop joins the domain and workers and releases the listening port')
            assert start(config={**cfg,'maxConnections':4096})['status']==0
            wide=wait('broker',lambda s:s.get('data',{}).get('state')=='listening');assert wide['data']['memoryBytes']<2*1024*1024
            limits=pathlib.Path('/proc/%d/limits'%child.pid).read_text().splitlines();limit=next(v for v in limits if v.startswith('Max open files'));assert int(limit.split()[3])>=4352
            request('remove',id='broker');passed('large configured capacity reserves IDs without per-client allocation and raises only the process soft FD limit')
            fd_before=len(list(pathlib.Path('/proc/%d/fd'%child.pid).iterdir()))
            for _ in range(4):
                assert start()['status']==0;wait('broker',lambda s:s.get('data',{}).get('state')=='listening');assert request('remove',id='broker')['status']==0
            fd_after=len(list(pathlib.Path('/proc/%d/fd'%child.pid).iterdir()));assert fd_after==fd_before,(fd_before,fd_after)
            passed('repeated start/remove leaves no file descriptors or stale owners')
    finally:
        for client in clients:client.close()
        child.stdin.close();child.wait(timeout=60);error=child.stderr.read();assert child.returncode==0,(child.returncode,error)
        assert 'ERROR: AddressSanitizer' not in error and 'runtime error:' not in error,error
    report={'ok':True,'groups':len(results),'results':results}
    if args.json:args.json.write_text(json.dumps(report,indent=2)+'\n')
    print(json.dumps({'ok':True,'groups':len(results)}),flush=True)
if __name__=='__main__':main()
