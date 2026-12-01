"""Adopt an untagged legacy tunnel twice; assert zero netlink mutations."""
from pathlib import Path
import hashlib,http.client,json,os,socket,subprocess,tempfile,time
from lanbridge_netns import Rig,ip
BASE=Path(__file__).resolve().parent.parent
with tempfile.TemporaryDirectory(prefix='gw-lb-adopt-') as directory:
    root=Path(directory)
    subprocess.run([os.environ.get('GW_TEST_LB_CONFIG',str(BASE/'tests/test_lanbridge_config')),str(root)],check=True)
    rig=Rig(root);proc=None
    try:
        package=json.loads((root/'package.json').read_text())
        ip('link','add','wg0','type','wireguard')
        subprocess.run(['wg','set','wg0','private-key',str(root/'wg.key'),'listen-port','51820',
            'peer',package['hub_pubkey'],'endpoint','127.0.0.1:51820','allowed-ips','100.64.0.0/10','persistent-keepalive','25'],check=True)
        ip('addr','add','100.64.42.2/24','dev','wg0');ip('link','set','wg0','mtu','1420','up')
        ip('route','add','100.64.0.0/10','dev','wg0')
        ip('link','add','vxlan-lb','type','vxlan','id','42','dev','wg0','remote','100.64.0.1','local','100.64.42.2','dstport','4789')
        ip('link','set','vxlan-lb','mtu','1370','up');rig.sync()
        original={x['ifname']:x['ifindex'] for x in json.loads(ip('-j','link','show')) if x['ifname'] in ('wg0','vxlan-lb')}
        state={'schema':1,'enabled':True,'autostart':True,'bootId':'test-boot-1','adopt':dict(original,br0=0)}
        (root/'gw-native.json').write_text(json.dumps(state))
        preserved={name:hashlib.sha256((root/name).read_bytes()).hexdigest() for name in ('gateway.conf','wg.key','wg.pub','gw-native.json','trust.json')}
        with socket.socket() as sock:sock.bind(('127.0.0.1',0));port=sock.getsockname()[1]
        env=dict(os.environ,GW_TOKEN='adopt-test-token',GW_DISABLE_NETWORK_SETUP='1',GW_UPLOAD_ROOT=str(root/'uploads'),
            GW_LANBRIDGE_ROOT=str(root),GW_LANBRIDGE_SYSFS=str(root/'sysfs'),**rig.environment())
        env.pop('GW_DISABLE_LANBRIDGE',None)
        for attempt in range(2):
            proc=subprocess.Popen([os.environ.get('GW_TEST_LB_HTTP',str(BASE/'tests/httpd_fixture')),str(port)],env=env,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
            until=time.monotonic()+15;status={}
            while time.monotonic()<until:
                try:
                    conn=http.client.HTTPConnection('127.0.0.1',port,timeout=2)
                    conn.request('GET','/api/settings/lanbridge',headers={'X-GW-Token':'adopt-test-token'})
                    response=conn.getresponse();status=json.loads(response.read());conn.close()
                    if response.status==200 and status.get('active') and not status.get('refreshing'):break
                except (OSError,http.client.HTTPException):pass
                time.sleep(.05)
            assert status.get('active') and status.get('native') and status.get('autostart'),status
            assert not status['busy'] and not status['pending']
            proc.terminate();_,err=proc.communicate(timeout=15);assert proc.returncode==0,err.decode();proc=None
            assert {x['ifname']:x['ifindex'] for x in json.loads(ip('-j','link','show')) if x['ifname'] in ('wg0','vxlan-lb')}==original
            assert not rig.mutations,rig.mutations
            assert all(hashlib.sha256((root/name).read_bytes()).hexdigest()==digest for name,digest in preserved.items())
            assert all(not x.get('ifalias') for x in json.loads(ip('-j','link','show')) if x['ifname'] in original)
        print('PASS untagged legacy WireGuard/VXLAN adoption and process restart preserve indices, keys, config and aliases with zero netlink mutations',flush=True)
    finally:
        try:
            if proc:proc.terminate();proc.communicate(timeout=15)
        finally:rig.close()
