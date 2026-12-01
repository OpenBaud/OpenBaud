"""Real C HTTP/disk/event loop with real kernel WG/VXLAN/bridge in unshare -n.
Private D-Bus, disposable keys and packet fault injection; no host mutations.
"""
from pathlib import Path
import concurrent.futures, hashlib, http.client, json, os, socket, subprocess, tempfile, time

BASE = Path(__file__).resolve().parent.parent
from lanbridge_netns import Rig,ip

def digest(path):return hashlib.sha256(path.read_bytes()).hexdigest() if path.exists() else None
def passed(message):print('PASS '+message,flush=True)

with tempfile.TemporaryDirectory(prefix='gw-lanbridge-test-') as directory:
    root=Path(directory)
    subprocess.run([os.environ.get('GW_TEST_LB_CONFIG',str(BASE/'tests/test_lanbridge_config')),str(root)],check=True)
    original=(root/'gateway.conf').read_bytes(); private_hash=digest(root/'wg.key')
    (root/'sysfs/eth9/device').mkdir(parents=True)
    (root/'sysfs/eth9/carrier').write_text('1\n')
    (root/'sysfs/eth0/device').mkdir(parents=True)
    rig=Rig(root)
    with socket.socket() as sock:sock.bind(('127.0.0.1',0));port=sock.getsockname()[1]
    env=dict(os.environ,GW_TOKEN='lanbridge-fixture-token',GW_DISABLE_NETWORK_SETUP='1',GW_UPLOAD_ROOT=str(root/'uploads'),
        GW_LANBRIDGE_ROOT=str(root),GW_LANBRIDGE_SYSFS=str(root/'sysfs'),GW_LANBRIDGE_DEBUG='1',**rig.environment())
    env.pop('GW_DISABLE_LANBRIDGE',None)
    proc=None
    def request(method='GET',path='/api/settings/lanbridge',data=None,token=True,setup=True):
        conn=http.client.HTTPConnection('127.0.0.1',port,timeout=4)
        headers={'Content-Type':'application/json'}
        if token:headers['X-GW-Token']='lanbridge-fixture-token'
        if setup:headers['X-GW-Setup']='1'
        try:
            conn.request(method,path,json.dumps(data) if data is not None else None,headers)
            response=conn.getresponse();body=response.read()
            return response.status,json.loads(body) if body else {}
        finally:conn.close()
    def wait(predicate,timeout=30):
        until=time.monotonic()+timeout;last={}
        while time.monotonic()<until:
            try:
                code,last=request()
                if code==200 and predicate(last):return last
            except (OSError,http.client.HTTPException):pass
            time.sleep(.16)
        raise AssertionError(('State timeout',last))
    def ready():return wait(lambda s:s.get('available') and not s.get('busy') and not s.get('refreshing'))
    def action(action,**args):
        if action=='check':(root/'probe-target').write_text(args.get('target','100.64.0.1'))
        until=time.monotonic()+10
        while True:
            s=ready()
            code,result=request('POST',data={'action':action,'revision':s['revision'],**args})
            if code!=409 or time.monotonic()>=until:return code,result
            time.sleep(.13)
    def start():
        global proc
        proc=subprocess.Popen([os.environ.get('GW_TEST_LB_HTTP',str(BASE/'tests/httpd_fixture')),str(port)],env=env,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
        ready()
    def stop():
        global proc
        if proc:
            proc.terminate();_,err=proc.communicate(timeout=15)
            if err:print(err.decode(errors='replace'),flush=True)
            assert proc.returncode==0,(proc.returncode,err.decode())
            proc=None
    def settled():return wait(lambda s:not s.get('busy') and not s.get('pending'))
    def confirm():
        s=wait(lambda s:s.get('canConfirm'));assert action('confirm',actionId=s['actionId'])[0]==200
        return settled()
    try:
        start();s=ready()
        assert not s['active'] and not s['autostart'] and s['configured'] and s['keySet']
        assert next(p for p in s['ports'] if p['name']=='eth9')['carrier']==1
        assert next(p for p in s['ports'] if p['name']=='eth0')['carrier']==-1
        (root/'sysfs/eth9/carrier').write_text('0\n')
        wait(lambda s:next(p for p in s['ports'] if p['name']=='eth9')['carrier']==0)
        (root/'sysfs/eth9/carrier').write_text('1\n')
        assert (root/'gateway.conf').read_bytes()==original and digest(root/'wg.key')==private_hash
        assert not s['signatureVerified'] and not (root/'gw-pending.json').exists()
        assert request(token=False)[0]==401
        assert request('POST',data={'action':'identity'},setup=False)[0]==403
        assert request('POST',data={'action':'apply','revision':'stale'})[0]==409
        assert action('apply',enabled='yes')[0]==400
        passed('read-only startup, private-key preservation, HTTP authentication, CSRF header and stale-revision rejection')
        (root/'slow-show').write_text('1.2')
        s=wait(lambda s:s.get('refreshing'));assert not s['busy'] and s['phase']=='idle'
        assert request('POST',data={'action':'apply','revision':'stale'})[0]==409
        begin=time.monotonic();code,accepted=request('POST',data={'action':'identity'})
        assert code==200 and accepted['busy'] and time.monotonic()-begin<.5
        assert request('POST',data={'action':'identity'})[0]==409
        (root/'slow-show').unlink();wait(lambda s:not s.get('busy') and '身份已就绪' in s.get('message',''))
        assert (root/'gateway.conf').read_bytes()==original and digest(root/'wg.key')==private_hash
        passed('background status scan keeps controls usable and accepts one bounded user action without HTTP blocking')
        package=json.loads((root/'package.json').read_text());tampered=dict(package,site_id=43)
        assert action('import',package=tampered)[0]==400
        assert (root/'gateway.conf').read_bytes()==original
        assert action('import',package=package,port='',addressMode='none',enabled=False,autostart=False)[0]==200
        s=wait(lambda s:s.get('canConfirm'));assert s['signatureVerified'] and s['remainingSec']>110
        assert set(s['previous'])=={'configured','active','autostart','siteId','port','addressMode','address'}
        assert not s['previous']['active'] and not s['previous']['autostart']
        assert request('POST',data={'action':'cancel','actionId':'wrong'})[0]==409
        assert action('cancel',actionId=s['actionId'])[0]==200;settled()
        assert (root/'gateway.conf').read_bytes()==original and not (root/'gw-assignment.json').exists()
        passed('signed offline import and explicit cancellation restore exact files and service flags')
        assert action('import',package=package,port='',addressMode='none')[0]==200
        wait(lambda s:s.get('canConfirm'));(root/'slow-show').write_text('1.2')
        s=wait(lambda s:s.get('refreshing'));assert s['canConfirm'] and s['canCancel'] and not s['busy']
        code,accepted=request('POST',data={'action':'confirm','actionId':s['actionId']});assert code==200 and accepted['busy']
        (root/'slow-show').unlink();settled()
        passed('confirmation during a periodic status scan succeeds without a retry or duplicate transaction')
        assert ready()['canRestore'] and (root/'gw-assignment.json').exists()
        assert action('restore')[0]==200;confirm()
        assert not (root/'gw-assignment.json').exists()
        passed('confirmation persists previous configuration; restore removes receipts that did not previously exist')
        s=ready();prior_revision=s['revision'];prior_config=(root/'gateway.conf').read_bytes()
        assert action('apply',autostart=True)[0]==200;s=confirm()
        assert s['autostart'] and not s['active'] and s['revision']!=prior_revision
        assert (root/'gateway.conf').read_bytes()==prior_config
        assert request('POST',data={'action':'apply','revision':prior_revision,'autostart':False})[0]==409
        assert action('apply',autostart=False)[0]==200;confirm()
        passed('changing only the saved boot intent rejects a stale configuration form')
        (root/'delay').write_text('2')
        assert action('apply',port='eth9',addressMode='none',enabled=True,autostart=True)[0]==200
        times=[]
        for _ in range(12):
            begin=time.monotonic();assert request(path='/api/status')[0]==200;times.append(time.monotonic()-begin);time.sleep(.08)
        assert max(times)<.5,times
        s=confirm();assert s['active'] and s['autostart'] and s['runtime']['wireguard'] and s['runtime']['vxlan'] and s['runtime']['bridge']
        assert action('check')[0]==200;s=wait(lambda s:not s.get('busy') and s.get('probe',{}).get('checkedAt'))
        assert s['probe']['result']=='reachable' and s['runtime']['lastHandshake']==0
        assert s['probe']['kind']=='hub' and s['probe']['revision']==s['revision']
        (root/'probe-wrong-nonce').touch();assert action('check')[0]==200
        s=wait(lambda s:not s.get('busy') and s.get('probe',{}).get('checkedAt'));assert s['probe']['result']=='no-response'
        (root/'probe-wrong-nonce').unlink()
        assert action('check',target='192.168.20.10')[0]==200
        s=wait(lambda s:not s.get('busy') and s.get('probe',{}).get('checkedAt'))
        assert s['probe']['kind']=='lan' and s['probe']['target']=='192.168.20.10'
        assert s['probe']['revision']==s['revision']
        (root/'sysfs/br0').rename(root/'sysfs/br0-hidden')
        code,_=action('check',target='192.168.20.11')
        assert code in (200,409)
        if code==200:wait(lambda s:not s.get('busy') and s.get('phase')=='error' and '接口尚未建立' in s.get('message',''))
        assert ready()['probe']['target']=='192.168.20.10'
        (root/'sysfs/br0-hidden').rename(root/'sysfs/br0')
        passed('native kernel WG/VXLAN/bridge and nonce-checked ICMP; HTTP stays responsive (max %.1f ms)'%(max(times)*1000))
        assert action('check',target='127.0.0.1')[0]==400
        assert action('check',target='224.0.0.1')[0]==400
        assert action('apply',port='eth0',addressMode='none',enabled=True)[0]==200
        s=wait(lambda s:not s.get('busy') and s.get('phase')=='error');assert not s['pending'] and s['active']
        passed('occupied management interface and invalid probe destinations are rejected')
        (root/'delay').unlink();(root/'fail-start').touch()
        before=(root/'gateway.conf').read_bytes()
        assert action('restart')[0]==200;s=settled()
        assert s['active'] and s['autostart'] and (root/'gateway.conf').read_bytes()==before
        passed('failed start automatically restores original files, running service and autostart')
        assert action('stop',autostart=False)[0]==200;wait(lambda s:s.get('canConfirm'));stop();start();s=settled()
        assert s['active'] and s['autostart'] and (root/'gateway.conf').read_bytes()==before
        passed('process restart recovers durable unconfirmed transaction')
        if not os.environ.get('GW_TEST_LANBRIDGE_FAST'):
            assert action('stop',autostart=False)[0]==200;s=wait(lambda s:s.get('canConfirm'))
            started=time.monotonic();s=wait(lambda s:not s.get('pending') and not s.get('busy'),timeout=135)
            assert time.monotonic()-started>=110 and s['active'] and s['autostart']
            passed('real 120-second confirmation deadline automatically restores configuration and service')
        else:s=ready();passed('fast mode: real 120-second deadline covered by the full suite')
        code,mcp=request('POST','/api/plugins/mcp',{'jsonrpc':'2.0','id':1,'method':'tools/list'})
        assert code==200 and 'gateway_lanbridge' in [x['name'] for x in mcp['result']['tools']]
        code,mcp=request('POST','/api/plugins/mcp',{'jsonrpc':'2.0','id':2,'method':'tools/call','params':{'name':'gateway_lanbridge','arguments':{'action':'status'}}})
        assert code==200 and not mcp['result']['isError'] and json.loads(mcp['result']['content'][0]['text'])['revision']==s['revision']
        assert private_hash==digest(root/'wg.key') and (root/'wg.key').read_text().strip() not in json.dumps(s)
        passed('Codex MCP exposes same status/control contract and never returns private key')
        indices=s['runtime']['wireguardIndex'],s['runtime']['vxlanIndex'],s['runtime']['bridgeIndex']
        stop();start();s=ready()
        assert s['active'] and indices==(s['runtime']['wireguardIndex'],s['runtime']['vxlanIndex'],s['runtime']['bridgeIndex']),(indices,s['runtime'],s['phase'])
        passed('process restart preserves actual kernel interfaces and their indices')
        assert action('stop',autostart=True)[0]==200;confirm();stop();start();s=ready()
        assert not s['active'] and s['autostart'] and not s['enabled']
        (root/'boot-id').write_text('test-boot-2\n');stop();start();s=wait(lambda s:s.get('active') and not s.get('busy'))
        assert s['autostart'] and s['enabled'] and json.loads((root/'gw-native.json').read_text())['adopt']=={}
        passed('a process restart honors stop; a new OS boot epoch follows native autostart')
        assert action('stop',autostart=False)[0]==200;confirm()
        assert action('apply',port='eth9',addressMode='none',enabled=True,autostart=False)[0]==200
        assert confirm()['active']
        before=(root/'gateway.conf').read_bytes()
        assert action('stop',autostart=True)[0]==200;wait(lambda s:s['canConfirm']);stop()
        ip('link','del','eth9');rig.sync()
        mark=len(rig.mutations)
        (root/'boot-id').write_text('test-boot-3\n');start();s=settled()
        assert not s['active'] and not s['enabled'] and not s['autostart']
        assert ('route',16) not in rig.mutations[mark:] and (root/'gateway.conf').read_bytes()==before
        assert not (root/'gw-pending.json').exists()
        ip('link','add','eth9','type','dummy');rig.sync()
        passed('an OS reboot rolls back an unconfirmed change without reactivating a stopped-autostart setup or waiting for a missing port')
        assert action('apply',enabled=True,autostart=True)[0]==200;assert confirm()['active']
        assert action('stop',autostart=False)[0]==200;wait(lambda s:s['canConfirm']);stop()
        ip('route','add','100.64.0.0/10','dev','eth0')
        (root/'boot-id').write_text('test-boot-4\n');start();s=ready()
        assert not s['pending'] and not s['active'] and s['enabled'] and s['autostart']
        assert not (root/'gw-pending.json').exists()
        passed('an OS reboot clears the rollback record before retrying autostart when the tunnel cannot come up')
        assert action('apply',enabled=False,autostart=False)[0]==200
        assert wait(lambda s:s['canConfirm'])['previous']['active']
        assert not confirm()['enabled']
        assert action('restore')[0]==200;s=wait(lambda s:s['canConfirm'])
        assert s['enabled'] and s['autostart'] and not s['active']
        assert confirm()['enabled']
        ip('route','del','100.64.0.0/10','dev','eth0')
        wait(lambda s:s['active'] and not s['busy'],timeout=55)
        passed('restoring an offline configuration preserves the saved enablement and resumes connection attempts after confirmation')
        assert action('stop',autostart=False)[0]==200;confirm()
        damaged=b'{"uuid":"00000000-0000-4000-8000-000000000000","broken":true}'
        (root/'gw-native-dhcp.json').write_bytes(damaged);assert action('start')[0]==200
        wait(lambda s:s.get('phase')=='recovering' and not s.get('busy'))
        assert (root/'gw-native-dhcp.json').read_bytes()==damaged and not any(x['ifname']=='wg0' for x in json.loads(ip('-j','link','show')))
        (root/'gw-native-dhcp.json').unlink();assert action('cancel',actionId=ready()['actionId'])[0]==200;settled()
        damaged=b'{"eth9":{"managed":true,"index":3,"broken":true}}'
        (root/'gw-native-ports.json').write_bytes(damaged)
        assert action('apply',port='eth9',addressMode='none',enabled=True)[0]==200
        wait(lambda s:s.get('phase')=='recovering' and not s.get('busy'))
        assert (root/'gw-native-ports.json').read_bytes()==damaged
        (root/'gw-native-ports.json').unlink();assert action('cancel',actionId=ready()['actionId'])[0]==200;settled()
        passed('damaged ownership journals remain intact and block mutation until repaired')
        (root/'delay-rename').touch();assert action('start')[0]==200
        until=time.monotonic()+10
        while True:
            state=json.loads((root/'gw-native-create.json').read_text()) if (root/'gw-native-create.json').exists() else {}
            if state.get('index'):break
            assert time.monotonic()<until;time.sleep(.02)
        stop();(root/'delay-rename').unlink();start();s=settled()
        assert not s['active'] and not (root/'gw-native-create.json').exists()
        assert not any(x['ifname'].startswith('lb-') for x in json.loads(ip('-j','link','show')))
        passed('a crash before interface rename cleans its recorded staging interface without claiming a foreign wg0')
        ip('route','add','100.64.0.0/10','dev','eth0')
        assert action('start')[0]==200;s=settled();assert not s['active']
        assert json.loads(ip('-j','route','show','100.64.0.0/10'))[0]['dev']=='eth0'
        ip('route','del','100.64.0.0/10','dev','eth0')
        passed('a conflicting existing route is preserved; failed native start restores desired state')
        ip('link','add','wg0','type','wireguard');s=wait(lambda s:s['runtime']['wireguard'])
        assert not s['active'];index=json.loads(ip('-j','link','show','wg0'))[0]['ifindex']
        assert action('start')[0]==200
        wait(lambda s:s.get('phase')=='error' and not s.get('pending') and not s.get('busy'))
        assert action('stop')[0]==200
        wait(lambda s:s.get('phase')=='recovering' and not s.get('busy'))
        assert json.loads(ip('-j','link','show','wg0'))[0]['ifindex']==index
        ip('link','del','wg0');assert action('cancel',actionId=ready()['actionId'])[0]==200;settled()
        passed('same-name foreign WireGuard interfaces are preserved; durable rollback can resume after the conflict is resolved')
        text=(root/'gateway.conf').read_text().replace('DHCP_ON_BRIDGE=no','DHCP_ON_BRIDGE=yes')
        (root/'gateway.conf').write_text(text)
        (root/'dhcp-delay-add').touch();assert action('start')[0]==200
        until=time.monotonic()+15
        while not (root/'gw-native-dhcp.json').exists() or 'create ' not in (root/'bus-events').read_text():
            assert time.monotonic()<until;time.sleep(.1)
        stop();(root/'dhcp-delay-add').unlink();start();s=settled()
        assert not s['active'] and not (root/'gw-native-dhcp.json').exists()
        passed('a crash after DHCP profile creation recovers its persisted UUID and deletes the inactive profile before rollback')
        unrecorded=root/'sysctls/bridge-nf-call-ip6tables'
        unrecorded.unlink()
        assert action('start')[0]==200;s=confirm();assert s['active']
        sysctl_journal=root/'gw-native-sysctls.json'
        legacy_sysctls=json.loads(sysctl_journal.read_text())
        assert legacy_sysctls.pop('bootId')=='test-boot-4'
        sysctl_journal.write_text(json.dumps(legacy_sysctls))
        unrecorded.write_text('1\n')
        assert any(a.get('local')=='172.30.42.2' for x in json.loads(ip('-j','addr','show','br0')) for a in x['addr_info'])
        indices=s['runtime']['wireguardIndex'],s['runtime']['vxlanIndex'],s['runtime']['bridgeIndex']
        stop();start();s=ready();assert s['active'] and indices==(s['runtime']['wireguardIndex'],s['runtime']['vxlanIndex'],s['runtime']['bridgeIndex'])
        (root/'dhcp-foreign').touch();assert action('stop',autostart=False)[0]==200
        wait(lambda s:s.get('phase')=='recovering' and not s.get('busy'))
        assert '172.30.42.2' in ip('-j','addr','show','br0')
        (root/'dhcp-foreign').unlink();assert action('cancel',actionId=ready()['actionId'])[0]==200;settled()
        assert action('stop',autostart=False)[0]==200;confirm()
        assert not (root/'gw-native-dhcp.json').exists() and not (root/'gw-native-ports.json').exists()
        assert 'managed eth9 True' in (root/'bus-events').read_text()
        assert all(p.read_text().strip()=='1' for p in (root/'sysctls').iterdir())
        passed('native DHCP uses no default route or DNS; validates active UUID, survives restart and restores prior NM/sysctl ownership')
        for boot in (None,'test-boot-3'):
            setting=root/'sysctls/bridge-nf-call-iptables'
            setting.write_text('0\n')
            saved={'bridge-nf-call-iptables':'1'}
            if boot: saved['bootId']=boot
            sysctl_journal.write_text(json.dumps(saved))
            wait(lambda s:not sysctl_journal.exists() and not s['busy'])
            assert setting.read_text()=='0\n'
        setting.write_text('1\n')
        passed('old-boot and unowned legacy sysctl records are discarded without changing the current bridge settings')
        lease=root/'gw-native-dhcp.json'
        lease.write_text(json.dumps({'uuid':'00000000-0000-4000-8000-0000000000ad',
                                     'bootId':(root/'boot-id').read_text().strip()}))
        wait(lambda s:not lease.exists() and not s.get('busy'))
        passed('an orphan DHCP UUID is retired after verifying absence again')
        assert action('provision',enabled=False,autostart=False,port='',addressMode='none')[0]==200;confirm()
        passed('platform provision verifies synthetic signed assignment and applies only requested local topology')
        (root/'broken-show').touch();s=wait(lambda s:not s.get('available') and not s.get('busy'))
        assert s['serviceKnown'] is False and s['serviceState']=='unknown' and s['serviceResult']==''
        assert '无法读取' in s['message']
        (root/'broken-show').unlink();s=ready()
        assert s['serviceKnown'] is True and s['message']==''
        passed('incomplete service observations are unknown and recovered scans clear only their stale error')
        for name in ('interrupted-show','bad-error'):
            (root/name).touch();wait(lambda s:not s.get('available') and not s.get('busy'));(root/name).unlink();ready()
        ip('link','add','extra-if','type','dummy');ip('link','set','extra-if','alias','x'*200)
        s=ready();assert s['available']
        passed('interrupted/malformed netlink replies fail closed; unrelated long interface aliases remain compatible')
        assert action('apply',enabled=False,autostart=False)[0]==200;wait(lambda s:s.get('canConfirm'))
        receipt=root/'gw-assignment.json'
        previous_receipt=receipt.read_bytes()
        replacement=previous_receipt+b'\n'
        receipt.write_bytes(replacement)
        s=ready();assert action('cancel',actionId=s['actionId'])[0]==200
        wait(lambda s:s.get('phase')=='recovering' and not s.get('busy'))
        assert receipt.read_bytes()==replacement and (root/'gw-pending.json').exists()
        receipt.write_bytes(previous_receipt)
        s=ready();assert action('cancel',actionId=s['actionId'])[0]==200;settled()
        passed('changing only the signed receipt is protected during rollback')
        assert action('apply',enabled=False,autostart=False)[0]==200;wait(lambda s:s.get('canConfirm'))
        external=(root/'gateway.conf').read_bytes()+b'# external admin change\n';(root/'gateway.conf').write_bytes(external)
        s=ready();assert action('cancel',actionId=s['actionId'])[0]==200
        wait(lambda s:s.get('phase')=='recovering' and '其他程序' in s.get('message',''))
        assert (root/'gateway.conf').read_bytes()==external and (root/'gw-pending.json').exists()
        passed('external configuration edits are preserved and reported instead of silently overwritten on rollback')
    finally:
        try:stop()
        finally:rig.close()
