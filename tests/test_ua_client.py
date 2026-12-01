"""Pure C client against an independent asyncua server, test dependency only."""
import asyncio,json,logging,struct,sys,tempfile,time
from pathlib import Path
from ua_test_support import credentials
from asyncua import Server,ua

async def check(binary,root,policy_id,subscribe,mode=ua.MessageSecurityMode.SignAndEncrypt):
    own_uri='urn:gateway:test:client';peer_uri='urn:gateway:test:server';namespace='urn:gateway:test:data'
    own,key=credentials(root,'client',own_uri);peer,peerkey=credentials(root,'server',peer_uri)
    import socket
    sock=socket.socket();sock.bind(('127.0.0.1',0));port=sock.getsockname()[1];sock.close();url=f'opc.tcp://127.0.0.1:{port}/gateway'
    server=Server();await server.init();server.set_endpoint(url);await server.set_application_uri(peer_uri)
    await server.load_certificate(str(peer));await server.load_private_key(str(peerkey))
    security_type=ua.SecurityPolicyType.NoSecurity if policy_id==3 else getattr(ua.SecurityPolicyType,('Basic256Sha256' if policy_id==1 else 'Aes256Sha256RsaPss')+'_'+mode.name)
    server.set_security_policy([security_type])
    ns=await server.register_namespace(namespace)
    temp=await server.nodes.objects.add_variable(ua.NodeId('temperature',ns),'Temperature',ua.Variant(21.5,ua.VariantType.Double));await temp.set_writable()
    await server.nodes.objects.add_variable(ua.NodeId('readonly',ns),'Read only',ua.Variant(7,ua.VariantType.Int32))
    enabled=await server.nodes.objects.add_variable(ua.NodeId('enabled',ns),'Enabled',False);await enabled.set_writable()
    proc=None;frames=[]
    async with server:
        reader,writer=await asyncio.open_connection('127.0.0.1',port)
        proc=await asyncio.create_subprocess_exec(binary,str(own) if policy_id!=3 else '-',str(key) if policy_id!=3 else '-',str(peer) if policy_id!=3 else '-',own_uri,peer_uri,url,namespace,str(policy_id),str(subscribe),str(mode.value),stdin=asyncio.subprocess.PIPE,stdout=asyncio.subprocess.PIPE,stderr=asyncio.subprocess.PIPE)
        async def exchange(frame=b'',command=None):
            payload=frame if command is None else struct.pack('<Id',*command);n=len(frame) if command is None else 0xffffffff
            proc.stdin.write(struct.pack('<IQQ',n,int(time.monotonic()*1000),int(time.time()*1000))+payload);await proc.stdin.drain()
            raw=await proc.stdout.readexactly(84);size,phase,error,revision,result=struct.unpack_from('<IIIQI',raw)
            values=[struct.unpack_from('<dIQ',raw,24+i*20) for i in range(3)]
            if size:
                output=await proc.stdout.readexactly(size);at=0
                while at<len(output):frames.append(output[at:at+4].decode());at+=struct.unpack_from('<I',output,at+4)[0]
                writer.write(output);await writer.drain()
            assert phase!=9,(phase,hex(error),frames)
            return phase,revision,result,values
        queue=asyncio.Queue()
        async def receive():
            try:
                while True:
                    h=await reader.readexactly(8);n=struct.unpack_from('<I',h,4)[0];assert 8<=n<=8192
                    await queue.put(h+await reader.readexactly(n-8))
            except Exception as e:await queue.put(e)
        task=asyncio.create_task(receive())
        async def step():
            try:frame=await asyncio.wait_for(queue.get(),.02)
            except asyncio.TimeoutError:frame=b''
            if isinstance(frame,Exception):raise frame
            return await exchange(frame)
        async def until(predicate,timeout=15):
            end=time.monotonic()+timeout
            while time.monotonic()<end:
                snapshot=await step()
                if predicate(snapshot):return snapshot
            raise AssertionError(('timed out',frames))
        try:
            await exchange();s=await until(lambda s:s[0]==8)
            assert [v[0] for v in s[3]]==[21.5,7,0] and all(v[1]==0 for v in s[3]),s
            await exchange(command=(0,26.5));s=await until(lambda s:s[2]==3 and s[3][0][0]==26.5 and s[3][0][1]==0)
            assert await temp.read_value()==26.5
            await temp.write_value(31.5,ua.VariantType.Double);await until(lambda s:s[3][0][0]==31.5 and s[3][0][1]==0)
            end=time.monotonic()+4.5
            while time.monotonic()<end:await step()
            assert frames.count('OPNF')>=2,frames
        except Exception:
            if proc.returncode is not None:print((await proc.stderr.read()).decode(),file=sys.stderr)
            raise
        finally:
            task.cancel();await asyncio.gather(task,return_exceptions=True);writer.close();await writer.wait_closed()
            if proc and proc.returncode is None:proc.stdin.close();await asyncio.wait_for(proc.wait(),10)
            if proc and proc.returncode:raise AssertionError((proc.returncode,(await proc.stderr.read()).decode(),frames))
    return {'policy':policy_id,'securityMode':mode.name,'subscribe':subscribe,'renewals':frames.count('OPNF')-1,'ok':True}

async def main():
    logging.basicConfig(level=logging.ERROR);results=[]
    with tempfile.TemporaryDirectory(prefix='ua-client-') as root:
        for policy in (1,2):
            for mode in [ua.MessageSecurityMode.SignAndEncrypt,ua.MessageSecurityMode.Sign]:
                for subscribe in (0,1):results.append(await check(str(Path(sys.argv[1]).resolve()),root,policy,subscribe,mode))
        for subscribe in (0,1):results.append(await check(str(Path(sys.argv[1]).resolve()),root,3,subscribe,ua.MessageSecurityMode.None_))
    print(json.dumps({'ok':True,'checks':results},indent=2))
if __name__=='__main__':asyncio.run(main())
