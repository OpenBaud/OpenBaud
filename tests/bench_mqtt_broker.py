#!/usr/bin/env python3
"""Loopback capacity sample, not a deployment capacity guarantee.
Independent OpenSSL clients share target CPU with the tested server."""
import argparse,concurrent.futures,json,os,pathlib,resource,select,socket,subprocess,tempfile,time
from test_secure_mqtt import create_ca,issue
from test_mqtt_broker import Client
from test_tls_server import context
ROOT=pathlib.Path(__file__).resolve().parents[1]
def main():
    parser=argparse.ArgumentParser();parser.add_argument('--probe',type=pathlib.Path,default=ROOT/'tools/mqtt_broker_probe');parser.add_argument('--fixture',type=pathlib.Path);parser.add_argument('--clients',type=int,default=512);parser.add_argument('--messages',type=int,default=32);parser.add_argument('--json',type=pathlib.Path);args=parser.parse_args()
    assert 1<=args.clients<=512 and 1<=args.messages<=32
    soft,hard=resource.getrlimit(resource.RLIMIT_NOFILE)
    if soft<2048:resource.setrlimit(resource.RLIMIT_NOFILE,(min(2048,hard),hard))
    with tempfile.TemporaryDirectory(prefix='gw-broker-bench-') as directory:
        root=pathlib.Path(directory);ca,ca_key=create_ca(root,'root');leaf,key=issue(root,'server',ca,ca_key,san='DNS:localhost')
        if args.fixture:
            with socket.socket() as temporary:temporary.bind(('127.0.0.1',0));port=temporary.getsockname()[1]
            child=subprocess.Popen([str(args.fixture)],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
            def request(action,**fields):
                child.stdin.write(json.dumps(dict(action=action,**fields))+'\n');child.stdin.flush();assert select.select([child.stdout],[],[],30)[0]
                value=json.loads(child.stdout.readline());assert value['status']==0,value;return value['result']
            cfg={'listenAddress':'127.0.0.1','port':port,'maxConnections':max(16,args.clients+1),'certificate':leaf.read_text(),'privateKey':key.read_text(),
                 'accounts':[{'username':'test-user','password':'test-password','clientPrefix':'scale-','allTopics':True}]}
            request('start',id='benchmark',plugin='benchmark',native={'protocol':'mqtt-broker'},config=cfg,tools=[{'name':'read_status'}])
            until=time.monotonic()+30
            while time.monotonic()<until:
                state=request('call',id='benchmark',tool='read_status',arguments={})
                if state.get('state')=='listening':break
                assert state.get('state')!='failed',state;time.sleep(.03)
            else:raise AssertionError(state)
        else:
            child=subprocess.Popen([str(args.probe),str(leaf),str(key),'scale'],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
            port=json.loads(child.stdout.readline())['port']
        class Host:pass
        host=Host();host.port=port;host.ctx=context(ca);host.clients=[]
        def connect(i):
            c=Client(host,'scale-%d'%i,keepalive=0);c.subscribe(('scale/data',1));return c
        payload=bytes(range(256))*16;clients=[]
        try:
            started=time.monotonic()
            with concurrent.futures.ThreadPoolExecutor(max_workers=32) as pool:clients=list(pool.map(connect,range(args.clients)))
            connect_seconds=time.monotonic()-started;publisher=Client(host,'scale-publisher',keepalive=0)
            proc=pathlib.Path('/proc/%d'%child.pid)
            status=proc.joinpath('status').read_text().splitlines();threads=int(next(line for line in status if line.startswith('Threads:')).split()[1]);assert threads==(5 if args.fixture else 3)
            def cpu():
                values=proc.joinpath('stat').read_text().split();return (int(values[13])+int(values[14]))/os.sysconf('SC_CLK_TCK')
            before=cpu();started=time.monotonic()
            for i in range(args.messages):publisher.publish('scale/data',payload,qos=1,id=i+1)
            def receive(c):
                for _ in range(args.messages):c.message('scale/data',payload,qos=1)
            with concurrent.futures.ThreadPoolExecutor(max_workers=32) as pool:list(pool.map(receive,clients))
            elapsed=time.monotonic()-started;cpu_seconds=cpu()-before
            rss=int(proc.joinpath('statm').read_text().split()[1])*os.sysconf('SC_PAGE_SIZE')
            for c in host.clients:c.close()
            if args.fixture:
                until=time.monotonic()+5
                while time.monotonic()<until:
                    stats=request('call',id='benchmark',tool='read_status',arguments={})
                    if not stats['connections'] and not stats['queued']:break
                    time.sleep(.03)
                request('remove',id='benchmark');child.stdin.close();child.wait(timeout=60);err=child.stderr.read();assert child.returncode==0,err
            else:
                out,err=child.communicate(input='stop\n',timeout=60);assert child.returncode==0,(child.returncode,err);stats=json.loads(out)
            count=args.clients*args.messages;assert stats['connections']==0 and stats['queued']==0 and stats.get('inbound_qos2',0)==0 and stats['delivered']==count,stats
            report={'ok':True,'mode':'native-adapter' if args.fixture else 'standalone-core','clients':args.clients,'threads':threads,'broker_domain_threads':3,'handshake_and_subscribe_seconds':round(connect_seconds,3),'payload_bytes':len(payload),'publishes':args.messages,'deliveries':count,
                'exchange_seconds':round(elapsed,3),'server_cpu_seconds':round(cpu_seconds,3),'payload_MiB_per_second':round(count*len(payload)/1048576/elapsed,3),'server_rss_bytes':rss,'stats':stats,
                'limitations':'Loopback, OpenSSL clients share CPU; one topic and QoS1 fanout only. Not a reconnect storm, soak test or production capacity guarantee.'}
            if args.json:args.json.write_text(json.dumps(report,indent=2)+'\n')
            print(json.dumps(report,indent=2),flush=True)
        finally:
            for c in host.clients:c.close()
            if child.poll() is None:
                if args.fixture:child.stdin.close();child.wait(timeout=60)
                else:child.communicate(input='stop\n',timeout=60)
if __name__=='__main__':main()
