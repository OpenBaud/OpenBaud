"""1024 instance boundaries in a private runtime and private HTTP/storage home.

Uses loopback simulated Modbus devices and native configuration packages only;
never touches production instances, physical serial ports or device outputs.
"""
import argparse,asyncio,contextlib,hashlib,json,os,resource,signal,socket,subprocess,tempfile,time,urllib.error,urllib.request
from pathlib import Path

def point(address=0):return dict(key='value',name='Value',function=3,address=address,type='uint16',byteOrder='AB')
def config(port):return dict(channels={'device':dict(transport='tcp',host='127.0.0.1',port=port)},unitId=1,pollInterval=10,timeoutMs=300)
def free_port():
    with socket.socket() as s:s.bind(('127.0.0.1',0));return s.getsockname()[1]

async def runtime_case(fixture):
    connections=set();jobs=set();delayed=False
    async def peer(reader,writer):
        nonlocal delayed
        connections.add(writer);jobs.add(asyncio.current_task())
        try:
            while True:
                header=await reader.readexactly(6);size=int.from_bytes(header[4:6],'big');body=await reader.readexactly(size)
                assert len(body)==6 and body[1]==3
                address=int.from_bytes(body[2:4],'big')
                if address==0 and not delayed:delayed=True;await asyncio.sleep(1)
                result=bytes((body[0],3,2))+(address+100).to_bytes(2,'big')
                writer.write(header[:4]+len(result).to_bytes(2,'big')+result);await writer.drain()
        except (asyncio.IncompleteReadError,ConnectionError,BrokenPipeError):pass
        finally:
            connections.discard(writer);writer.close()
            with contextlib.suppress(ConnectionError):await writer.wait_closed()
            jobs.discard(asyncio.current_task())
    server=await asyncio.start_server(peer,'127.0.0.1',0,backlog=2048);port=server.sockets[0].getsockname()[1]
    def inherited_limit():
        _,hard=resource.getrlimit(resource.RLIMIT_NOFILE)
        resource.setrlimit(resource.RLIMIT_NOFILE,(1024,hard))
    p=await asyncio.create_subprocess_exec(str(fixture),stdin=asyncio.subprocess.PIPE,stdout=asyncio.subprocess.PIPE,stderr=asyncio.subprocess.PIPE,limit=16*1024*1024,preexec_fn=inherited_limit)
    async def req(action,expected=0,**kw):
        p.stdin.write((json.dumps(dict(action=action,**kw))+'\n').encode());await p.stdin.drain()
        raw=await asyncio.wait_for(p.stdout.readline(),10);assert raw,(p.returncode,action)
        value=json.loads(raw);assert value['status']==expected,(action,value);return value['result']
    async def start(index,id=None):return await req('start',id=id or 'capacity-%04d'%index,plugin='capacity',version='1.0.0',native=dict(protocol='modbus-tcp',points=[point(index)]),config=config(port))
    try:
        before=await req('resources');assert before['instanceLimit']==1024 and before['fdSoftLimit']>=4352
        started=time.monotonic()
        await start(0)
        until=time.monotonic()+3
        while True:
            first=await req('inspect',id='capacity-0000')
            if first.get('error'):break
            assert time.monotonic()<until,first;await asyncio.sleep(.03)
        for i in range(1,1024):await start(i)
        await req('start',expected=429,id='capacity-overflow',native=dict(protocol='modbus-tcp',points=[point()]),config=config(port))
        until=time.monotonic()+20;seen_timeout=True
        while True:
            rows=await req('snapshot');assert len(rows)<=1024;good=0
            if len(rows)<1024:
                assert time.monotonic()<until,len(rows);await asyncio.sleep(.1);continue
            for row in rows:
                index=int(row['id'].split('-')[-1]);data=row.get('data',{})
                if data.get('ok'):
                    assert data['channels'][0]['value']==index+100;good+=1
                elif index==0 and row.get('error'):seen_timeout=True
            if good==1024:break
            assert time.monotonic()<until,(good,rows[0]);await asyncio.sleep(.1)
        # A full runtime still permits replacing an existing instance and reusing a removed slot.
        await req('start',id='capacity-0512',plugin='capacity',version='2.0.0',native=dict(protocol='modbus-tcp',points=[point(2000)]),config=config(port))
        await req('remove',id='capacity-1023');await start(1023,id='capacity-reused')
        until=time.monotonic()+5
        while True:
            row=await req('inspect',id='capacity-0512')
            if row.get('data',{}).get('ok'):assert row['data']['channels'][0]['value']==2100;break
            assert time.monotonic()<until;await asyncio.sleep(.03)
        busy=await req('resources');assert busy['threads']==before['threads'] and busy['fds']>=before['fds']+1024
        for i in range(1023):await req('remove',id='capacity-%04d'%i)
        await req('remove',id='capacity-reused')
        after=await req('resources');assert after['threads']==before['threads'] and after['fds']==before['fds'],(before,after)
        return dict(case='1024 real loopback native instances, exact values, overflow refusal, update/reuse and FD/thread recovery',ok=True,seconds=round(time.monotonic()-started,3),before=before,busy=busy,after=after,slowPeerTimeoutObserved=seen_timeout)
    finally:
        p.stdin.close();await asyncio.wait_for(p.wait(),20);errors=(await p.stderr.read()).decode(errors='replace')
        assert p.returncode==0 and 'ERROR: AddressSanitizer' not in errors and 'runtime error:' not in errors,(p.returncode,errors[-2000:])
        server.close();await server.wait_closed()
        for writer in list(connections):writer.close()
        if jobs:await asyncio.wait_for(asyncio.gather(*list(jobs),return_exceptions=True),5)

def http_case(root):
    with tempfile.TemporaryDirectory(prefix='gw-capacity-api-',dir=root/'.build') as temp:
        home=Path(temp);(home/'.codex').mkdir();storage=home/'gateway';port=free_port()
        (home/'device-type').write_text('fixture');(home/'device-config').write_text(json.dumps({'fixture':{'file-map':{}}}))
        env=dict(os.environ,HOME=str(home),CODEX_HOME=str(home/'.codex'),GW_PLUGIN_USER_HOME=str(home),GW_PLUGIN_HOME=str(storage),GW_DEVICE_CONFIG=str(home/'device-config'),GW_DEVICE_TYPE=str(home/'device-type'),GW_UPLOAD_DIR=str(home/'uploads'),GW_TOKEN='capacity-fixture-token',GW_PLUGIN_SDK=str(root/'sdk'),GW_PLUGIN_URL='http://127.0.0.1:%d/api/plugins'%port)
        def launch():return subprocess.Popen([str(root/'tests/httpd_fixture'),str(port)],env=env,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
        p=launch()
        def action(verb,expected=200,**kw):
            request=urllib.request.Request(env['GW_PLUGIN_URL'],data=json.dumps(dict(action=verb,**kw)).encode(),headers={'Content-Type':'application/json','X-GW-Setup':'1','X-GW-Token':env['GW_TOKEN']})
            try:
                with urllib.request.urlopen(request,timeout=35) as r:code=r.status;data=json.load(r)
            except urllib.error.HTTPError as e:code=e.code;data=json.load(e)
            assert code==expected,(verb,code,data);return data
        def ready():
            end=time.monotonic()+15
            while True:
                try:return action('list')
                except OSError:
                    assert time.monotonic()<end;time.sleep(.05)
        def stop():
            p.send_signal(signal.SIGTERM);p.wait(timeout=30);errors=p.stderr.read().decode(errors='replace');assert p.returncode==0,(p.returncode,errors[-1000:])
        started=time.monotonic()
        try:
            assert ready()['instanceLimit']==1024
            package=action('native.save',definition=dict(id='capacity-api',name='Capacity API',version='1.0.0',protocol='modbus-tcp',points=[point()]))
            installed=json.loads((storage/'state.json').read_text())['plugins'][0];manifest=Path(installed['directory'])/'gateway-plugin.json';digest=hashlib.sha256(manifest.read_bytes()).hexdigest()
            saved=[];cfg=config(9);cfg['fixturePadding']='x'*5000
            for i in range(1024):
                item=action('instance.save',plugin=package['id'],name='Capacity %04d'%i,enabled=False,config=cfg);saved.append(item['id'])
            action('instance.save',expected=429,plugin=package['id'],name='Overflow',enabled=False,config=cfg)
            # Updating a full catalog and deleting/replacing one entry remain available.
            action('instance.save',id=saved[512],plugin=package['id'],name='Updated at capacity',enabled=False,config=cfg)
            action('instance.remove',id=saved[-1]);replacement=action('instance.save',plugin=package['id'],name='Reused slot',enabled=False,config=cfg);saved[-1]=replacement['id']
            size=(storage/'state.json').stat().st_size;assert size>4*1024*1024
            listing=action('list');assert len(listing['instances'])==1024 and {x['id'] for x in listing['instances']}==set(saved)
            assert not any(x['enabled'] for x in listing['instances'])
            assert len(json.dumps(listing))>2*1024*1024
            cli=subprocess.run([str(root/'gw-agent'),'--plugin','list'],env=env,capture_output=True,text=True,timeout=40)
            summary=json.loads(cli.stdout) if cli.returncode==0 else {}   # the model's list groups a model past 50 devices (docs/94 §5.4)
            assert len(summary.get('instances',[]))==10 and summary['instanceGroups'][0]['devices']==1024,cli.stderr[-1000:]
            cli=subprocess.run([str(root/'gw-agent'),'--plugin','request',json.dumps(dict(action='list',view='full'))],env=env,capture_output=True,text=True,timeout=40)
            assert cli.returncode==0 and len(json.loads(cli.stdout)['instances'])==1024,cli.stderr[-1000:]
            # Keep one full directory open while another reader completes, then
            # abandon its body and exercise the MCP envelope on the same service.
            slow=urllib.request.urlopen(urllib.request.Request(env['GW_PLUGIN_URL'],
                headers={'X-GW-Token':env['GW_TOKEN']}),timeout=15)
            with slow:
                assert int(slow.headers['Content-Length'])>2*1024*1024
                assert slow.read(1)==b'{'
                assert len(action('list')['instances'])==1024
            rpc={'jsonrpc':'2.0','id':21,'method':'tools/call','params':{'name':'gateway_plugins','arguments':{'action':'list','view':'full'}}}
            request=urllib.request.Request(env['GW_PLUGIN_URL']+'/mcp',data=json.dumps(rpc).encode(),
                headers={'Content-Type':'application/json','X-GW-Setup':'1','X-GW-Token':env['GW_TOKEN']})
            with urllib.request.urlopen(request,timeout=35) as response:
                reply=json.load(response)
            assert reply['id']==21 and not reply['result']['isError']
            assert len(json.loads(reply['result']['content'][0]['text'])['instances'])==1024
            stop();p=launch();listing=ready();assert len(listing['instances'])==1024 and {x['id'] for x in listing['instances']}==set(saved)
            assert not any(x['enabled'] for x in listing['instances'])
            assert hashlib.sha256(manifest.read_bytes()).hexdigest()==digest
            return dict(case='1024 saved instances, 1025 refusal, update/delete/reuse, >4MiB restart and >2MiB HTTP/CLI listing',ok=True,seconds=round(time.monotonic()-started,3),stateBytes=size,instanceLimit=listing['instanceLimit'])
        finally:
            if p.poll() is None:stop()

def main():
    parser=argparse.ArgumentParser();parser.add_argument('--root',type=Path,default=Path(__file__).resolve().parents[1]);parser.add_argument('--fixture',type=Path);parser.add_argument('--runtime-only',action='store_true');parser.add_argument('--json',type=Path);args=parser.parse_args();root=args.root.resolve()
    soft,hard=resource.getrlimit(resource.RLIMIT_NOFILE);resource.setrlimit(resource.RLIMIT_NOFILE,(max(soft,min(hard,8192)),hard))
    checks=[asyncio.run(runtime_case(args.fixture or root/'tests/plugin_runtime_fixture'))]
    print('PASS '+checks[-1]['case'],flush=True)
    if not args.runtime_only:checks.append(http_case(root));print('PASS '+checks[-1]['case'],flush=True)
    result=dict(ok=True,checks=checks)
    if args.json:args.json.write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps(result,indent=2),flush=True)
if __name__=='__main__':main()
