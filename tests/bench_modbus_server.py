#!/usr/bin/env python3
"""Target loopback sample using independent Python clients; not a capacity promise."""
import argparse,concurrent.futures,json,os,pathlib,time
from test_plugin_modbus_server import Runtime,Client,config
ROOT=pathlib.Path(__file__).resolve().parents[1]
def main():
    p=argparse.ArgumentParser();p.add_argument('--fixture',type=pathlib.Path,default=ROOT/'tests/plugin_runtime_fixture');p.add_argument('--clients',type=int,default=128);p.add_argument('--requests',type=int,default=256);p.add_argument('--json',type=pathlib.Path);args=p.parse_args()
    assert 1<=args.clients<=256 and 1<=args.requests<=4096
    rt=Runtime(args.fixture);clients=[]
    try:
        cfg=config();cfg['maxConnections']=max(64,args.clients);rt.start('benchmark',cfg);rt.ready('benchmark')
        clients=[Client(cfg['port']) for _ in range(args.clients)];rt.wait('benchmark',lambda s:s.get('data',{}).get('connections')==args.clients)
        proc=pathlib.Path('/proc/%d'%rt.child.pid)
        threads=int(next(s for s in proc.joinpath('status').read_text().splitlines() if s.startswith('Threads:')).split()[1]);assert threads==2
        def cpu():
            fields=proc.joinpath('stat').read_text().split();return (int(fields[13])+int(fields[14]))/os.sysconf('SC_CLK_TCK')
        def exchange(c):
            samples=[]
            for _ in range(args.requests):
                start=time.monotonic();c.call(bytes.fromhex('0300000001'),bytes.fromhex('0302000b'));samples.append((time.monotonic()-start)*1000)
            return samples
        start=time.monotonic();before=cpu()
        with concurrent.futures.ThreadPoolExecutor(max_workers=32) as pool:latency=[n for group in pool.map(exchange,clients) for n in group]
        elapsed=time.monotonic()-start;used=cpu()-before;latency.sort();rss=int(proc.joinpath('statm').read_text().split()[1])*os.sysconf('SC_PAGE_SIZE')
        for c in clients:c.close()
        state=rt.wait('benchmark',lambda s:s.get('data',{}).get('connections')==0)['data'];assert state['requests']==args.clients*args.requests and state['exceptions']==0,state
        report={'ok':True,'clients':args.clients,'requests_per_client':args.requests,'requests':len(latency),'seconds':round(elapsed,3),'requests_per_second':round(len(latency)/elapsed,1),
                'server_cpu_seconds':round(used,3),'server_threads':threads,'server_rss_sample_bytes':rss,
                'round_trip_ms':{'median':round(latency[len(latency)//2],3),'p95':round(latency[int(len(latency)*.95)],3),'p99':round(latency[int(len(latency)*.99)],3),'max':round(max(latency),3)},
                'limitations':'Loopback, one uint16 read per request, 32 active Python worker threads; clients and server share target CPU. No LAN, maximum-capacity or soak guarantee.'}
        if args.json:args.json.write_text(json.dumps(report,indent=2)+'\n')
        print(json.dumps(report,indent=2),flush=True)
    finally:
        for c in clients:c.close()
        rt.close()
if __name__=='__main__':main()
