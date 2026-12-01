"""asyncua client against independently implemented pure C server core."""
import asyncio,json,logging,sys,tempfile
from pathlib import Path
from ua_test_support import credentials,CoreBridge
from asyncua import Client,ua
from asyncua.crypto.security_policies import SecurityPolicyBasic256Sha256,SecurityPolicyAes256Sha256RsaPss

class Changes:
    def __init__(self):self.values=asyncio.Queue()
    def datachange_notification(self,node,value,data):self.values.put_nowait((node.nodeid,value,data.monitored_item.Value.StatusCode.value))

async def check(binary,root,policy,policy_id,bits=2048,mode=ua.MessageSecurityMode.SignAndEncrypt):
    own_uri='urn:gateway:test:server';peer_uri='urn:gateway:test:client'
    own,key=credentials(root,'server',own_uri,bits);peer,peerkey=credentials(root,'client',peer_uri,bits)
    # Reserve an OS-assigned loopback port, then fill the exact advertised URL.
    import socket
    sock=socket.socket();sock.bind(('127.0.0.1',0));port=sock.getsockname()[1];sock.close()
    url=f'opc.tcp://127.0.0.1:{port}/gateway'
    bridge=CoreBridge([binary,own if policy else '-',key if policy else '-',peer if policy else '-',own_uri,peer_uri,url,'urn:gateway:test:data',policy_id,mode.value])
    listener=await asyncio.start_server(bridge.accept,'127.0.0.1',port)
    client=Client(url,timeout=15);client.application_uri=peer_uri;client.secure_channel_timeout=4000
    if policy:await client.set_security(policy,str(peer),str(peerkey),server_certificate=str(own),mode=mode)
    try:
        async with client:
            assert await client.get_namespace_array()==['http://opcfoundation.org/UA/',own_uri,'urn:gateway:test:data']
            node=client.get_node('ns=2;s=temperature');ro=client.get_node('ns=2;s=readonly');enabled=client.get_node('ns=2;s=enabled')
            assert await node.read_value()==21.5
            await node.write_value(24.25,ua.VariantType.Double);assert await node.read_value()==24.25
            await enabled.write_value(True,ua.VariantType.Boolean);assert await enabled.read_value() is True
            try:await ro.write_value(9,ua.VariantType.Int32)
            except ua.UaStatusCodeError as e:assert e.code==ua.StatusCodes.BadNotWritable
            else:raise AssertionError('read-only write accepted')
            children=await client.nodes.objects.get_children();assert ua.NodeId('Gateway',2) in [n.nodeid for n in children]
            children=await client.get_node('ns=2;s=Gateway').get_children();assert len(children)==3
            handler=Changes();sub=await client.create_subscription(100,handler);handle=await sub.subscribe_data_change(node)
            _,value,quality=await asyncio.wait_for(handler.values.get(),5);assert value==24.25 and quality==0
            await node.write_value(25.5,ua.VariantType.Double)
            _,value,quality=await asyncio.wait_for(handler.values.get(),5);assert value==25.5 and quality==0
            # Cross an actual token renewal without resetting sequence numbers.
            await asyncio.sleep(4.2);assert await node.read_value()==25.5
            await sub.unsubscribe(handle);await sub.delete()
    finally:
        listener.close();await listener.wait_closed()
        if bridge.tasks:await asyncio.wait_for(asyncio.gather(*list(bridge.tasks)),10)
        if bridge.errors:raise AssertionError({'bridge':bridge.errors,'frames':bridge.frames})
    assert not bridge.errors,bridge.errors
    assert bridge.frames.count('OPNF')>=2,bridge.frames
    return {'policy':policy.__name__ if policy else 'None','securityMode':mode.name,'bits':bits,'frames':len(bridge.frames),'renewals':bridge.frames.count('OPNF')-1,'ok':True}

async def main():
    logging.basicConfig(level=logging.ERROR);binary=str(Path(sys.argv[1]).resolve());results=[]
    with tempfile.TemporaryDirectory(prefix='ua-server-') as root:
        for policy,n in [(SecurityPolicyBasic256Sha256,1),(SecurityPolicyAes256Sha256RsaPss,2)]:
            for mode in [ua.MessageSecurityMode.SignAndEncrypt,ua.MessageSecurityMode.Sign]:
                results.append(await check(binary,root,policy,n,mode=mode))
        results.append(await check(binary,root,None,3,mode=ua.MessageSecurityMode.None_))
    print(json.dumps({'ok':True,'checks':results},indent=2))
if __name__=='__main__':asyncio.run(main())
