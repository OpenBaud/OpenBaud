"""Bootstrap survives missing Codex/network. All writes use a temp directory/private bus."""
import contextlib
import http.client
import json
import os
from pathlib import Path
import signal
import socket
import stat
import subprocess
import tempfile
import time
import uuid

ROOT = Path(__file__).resolve().parents[1]

def until(fn, timeout=6):
    end = time.monotonic()+timeout
    while time.monotonic() < end:
        try:
            value = fn()
            if value: return value
        except (OSError, http.client.HTTPException, json.JSONDecodeError): pass
        time.sleep(.02)
    raise AssertionError('condition did not become true')

with tempfile.TemporaryDirectory(prefix='gw-setup-test-') as tmp:
    home = Path(tmp)
    (home/'config.toml').write_text('model="legacy"\nmodel_provider="fixture"\n[model_providers.fixture]\nbase_url="https://example.invalid/v1"\nexperimental_bearer_token="legacy-secret"\n')
    processes = []
    log = (home/'server.log').open('w+')
    try:
        daemon = subprocess.Popen(['dbus-daemon','--session','--nofork','--print-address=1'], stdout=subprocess.PIPE, text=True)
        processes.append(daemon)
        bus_address = daemon.stdout.readline().strip()
        assert bus_address.startswith('unix:') and '/run/dbus/system_bus_socket' not in bus_address
        nm_log = home/'network.json'
        nm_faults = home/'faults.json'
        def network_faults(**values):
            scratch=nm_faults.with_suffix('.tmp')
            scratch.write_text(json.dumps(values))
            scratch.replace(nm_faults)
        env = dict(os.environ, CODEX_HOME=tmp, GW_SETTINGS_PATH=str(home/'settings.json'), GW_TOKEN='setup-token',
                   GW_UPLOAD_DIR=str(home/'uploads'), GW_RNDIS_CONFIG=str(home/'rndis.ini'), GW_NTP_CONFIG=str(home/'ntp.conf'), GW_DBUS_ADDRESS=bus_address,
                   GW_TEST_DBUS_ADDRESS=bus_address, GW_TEST_NM_LOG=str(nm_log), GW_TEST_NM_FAULTS=str(nm_faults))
        env.pop('GW_DISABLE_NETWORK_SETUP', None)
        fake_nm = subprocess.Popen(['python3',str(ROOT/'tests/fake_network_manager.py')],env=env,stdout=log,stderr=log)
        processes.append(fake_nm)
        until(lambda:nm_log.exists())
        with socket.socket() as sock:
            sock.bind(('127.0.0.1',0)); port=sock.getsockname()[1]
        def launch():
            proc = subprocess.Popen([str(ROOT/'tests/event_fixture'),str(port),str(home/'no-codex-installed'),tmp],env=env,stdout=log,stderr=log)
            processes.append(proc)
            return proc
        app=launch()
        def request(path, body=None, setup=True, auth=True):
            conn=http.client.HTTPConnection('127.0.0.1',port,timeout=3)
            headers={'Content-Type':'application/json'}
            if auth: headers['X-GW-Token']='setup-token'
            if setup: headers['X-GW-Setup']='1'
            try:
                conn.request('GET' if body is None else 'POST',path,None if body is None else json.dumps(body),headers)
                res=conn.getresponse(); data=res.read(); return res.status, json.loads(data)
            finally: conn.close()
        def snapshot(): return request('/api/settings')[1]
        def apply_body(body):
            current = next(row['current'] for row in snapshot()['network']['devices'] if row['name']==body['interface'])
            return {**body,'requestId':uuid.uuid4().hex,'baseRevision':current['revision']}
        def apply(body): return request('/api/settings/network/apply',apply_body(body))
        def nm_state(): return json.loads(nm_log.read_text())
        def confirmable(): return until(lambda:(s:=snapshot()['network'])['canConfirm'] and s)
        def settle_config():
            return until(lambda:(s:=snapshot()['network'])['available'] and s['phase']!='applying' and not s['refreshing'] and s)
        until(lambda:request('/api/status')[0]==200)
        s=snapshot(); assert s['model']['model']=='legacy' and s['model']['keySet']
        assert 'legacy-secret' not in json.dumps(s)
        assert request('/api/status')[1]['conn']['state']=='dead'
        assert request('/api/settings', auth=False)[0]==401
        body={'revision':0,'model':'new-model','baseUrl':'https://example.invalid/v1','apiKey':''}
        assert request('/api/settings/model',body,setup=False)[0]==403
        assert request('/api/settings/model',{**body,'baseUrl':'https://different.invalid/v1'})[0]==400
        assert request('/api/settings/model',{**body,'baseUrl':'https://key@different.invalid/v1','apiKey':'new-secret'})[0]==400
        code,res=request('/api/settings/model',body); assert code==200 and res['revision']==1 and res['restartQueued'],(code,res)
        assert 'legacy-secret' not in json.dumps(res)
        assert stat.S_IMODE((home/'settings.json').stat().st_mode)==0o600
        saved=json.loads((home/'settings.json').read_text()); assert saved['apiKey']=='legacy-secret'
        assert request('/api/settings/model',body)[0]==409
        assert request('/api/settings/restart-codex',{})[0]==200
        app.terminate(); app.wait(timeout=6)
        app=launch(); until(lambda:request('/api/status')[0]==200)
        assert snapshot()['model']['revision']==1 and snapshot()['model']['source']=='gateway'
        print('PASS no-Codex setup, legacy import, secret redaction, atomic 0600 save, revision conflicts and restart persistence',flush=True)

        until(lambda: snapshot()['network']['available'] and snapshot()['network']['devices'])
        assert [d['name'] for d in snapshot()['network']['devices']]==['eth-test','wlan0']
        ethernet,wifi=snapshot()['network']['devices']
        current=ethernet['current']
        assert current['known'] and current['supported'] and current['method']=='manual',current
        assert current['address']=='192.0.2.7' and current['prefix']==24 and current['gateway']=='192.0.2.1',current
        assert current['dns']==['192.0.2.1'],current
        assert current['purpose']=='keep',current
        assert wifi['current']['known'] and wifi['current']['method']=='auto'
        assert len(wifi['networks'])==2 and all(a['supported'] for a in wifi['networks']),wifi
        assert wifi['networks'][0]['ssid']=='Fixture Wi-Fi' and not wifi['networks'][0]['open']
        assert wifi['networks'][1]['open'] and wifi['networks'][1]['strength']==95 and wifi['networks'][0]['strength']==81
        assert 'password' not in json.dumps(snapshot()['network'])
        assert request('/api/settings/network/refresh',{'interface':'wlan0'})[0]==200
        until(lambda:'scan' in json.loads(nm_log.read_text())['events'])
        time.sleep(2.5)
        print('PASS effective static configuration and DNS, disconnected Wi-Fi defaults, AP discovery and scan without secrets',flush=True)
        body={'interface':'eth-test','method':'manual','address':'192.0.2.8','prefix':24,'gateway':'192.0.2.1','dns':['192.0.2.1']}
        assert request('/api/settings/network/apply',{**body,'interface':'p2p0'})[0]==400
        assert request('/api/settings/network/apply',{**body,'prefix':0})[0]==400
        assert request('/api/settings/network/apply',{**body,'purpose':'invalid'})[0]==400
        assert request('/api/settings/network/apply',{**body,'purpose':True})[0]==400
        network_faults(advancedIp=True)
        first=apply_body(body)
        code,res=request('/api/settings/network/apply',first); assert code==200,(code,res)
        ready=until(lambda:(s:=snapshot()['network'])['canConfirm'] and s)
        assert ready['purpose']=='keep'
        serialized=json.loads(nm_log.read_text());assert serialized['local4'] and not serialized['local6'] and serialized['dnsCount']==1,serialized
        assert request('/api/settings/network/apply',{**first,'requestId':uuid.uuid4().hex})[0]==409
        assert request('/api/settings/network/apply',first)[1]['actionId']==ready['actionId']
        assert request('/api/settings/network/confirm',{'actionId':999})[0]==409
        assert request('/api/settings/network/confirm',{'actionId':ready['actionId']})[0]==200
        until(lambda:nm_state()['events'][-4:]==['checkpoint','activate','save','confirm'])
        network_faults()
        print('PASS trial and confirmation retain static routes, DNS search and manual IPv6',flush=True)
        settle_config()
        assert snapshot()['network']['phase']=='saved'
        status, stale = request('/api/settings/network/apply',{**first,'requestId':uuid.uuid4().hex})
        assert status==409 and '配置已变化' in stale['error'],stale
        until(lambda:apply({**body,'purpose':'local'})[0]==200)
        ready=until(lambda:(value:=snapshot()['network'])['canConfirm'] and value)
        assert ready['purpose']=='local' and ready['interface']=='eth-test'
        serialized=json.loads(nm_log.read_text());assert serialized['local4'] and serialized['local6'] and not serialized['gateway'] and serialized['dnsCount']==0,serialized
        assert serialized['checkpointDevice'].endswith('/Devices/1')
        assert request('/api/settings/network/confirm',{'actionId':ready['actionId']})[0]==200
        until(lambda: snapshot()['network']['devices'][0]['current']['purpose']=='local')
        until(lambda:apply(body)[0]==200)
        ready=until(lambda:(value:=snapshot()['network'])['canConfirm'] and value)
        assert ready['purpose']=='local','Older callers must retain existing restrictions'
        assert request('/api/settings/network/cancel',{'actionId':ready['actionId']})[0]==200
        until(lambda:'rollback' in json.loads(nm_log.read_text())['events'])
        wifi_body={'interface':'wlan0','method':'auto','purpose':'local','ssid':'Fixture Wi-Fi','password':'fixture-password'}
        until(lambda:apply(wifi_body)[0]==200)
        ready=until(lambda:(value:=snapshot()['network'])['canConfirm'] and value)
        serialized=json.loads(nm_log.read_text());assert serialized['checkpointDevice'].endswith('/Devices/4') and serialized['local4'] and serialized['local6'],serialized
        assert ready['interface']=='wlan0' and ready['purpose']=='local' and 'fixture-password' not in json.dumps(ready)
        assert request('/api/settings/network/confirm',{'actionId':ready['actionId']})[0]==200
        until(lambda:json.loads(nm_log.read_text())['saved'])
        until(lambda:apply({**body,'purpose':'internet'})[0]==200)
        ready=until(lambda:(value:=snapshot()['network'])['canConfirm'] and value)
        serialized=json.loads(nm_log.read_text());assert not serialized['local4'] and not serialized['local6'] and serialized['gateway']=='192.0.2.1' and serialized['dnsCount']==1,serialized
        assert request('/api/settings/network/cancel',{'actionId':ready['actionId']})[0]==200
        until(lambda:snapshot()['network']['phase'] in ('error','idle'))
        print('PASS selected-interface checkpoints, local static/Wi-Fi DHCP, IPv4/IPv6 default-route and DNS restrictions, persistence, legacy retention and explicit undo',flush=True)
        # The snapshot must not authorize a mutation if NM changed before the next periodic read.
        settle_config()
        external=apply_body(body)
        count=nm_state()['events'].count('checkpoint')
        network_faults(appliedVersionDelta=1)
        assert request('/api/settings/network/apply',external)[0]==200
        until(lambda:snapshot()['network']['phase']=='error' and '配置已变化' in snapshot()['network']['message'])
        assert nm_state()['events'].count('checkpoint')==count

        network_faults(enterprise=True)
        app.terminate();app.wait(timeout=6)
        app=launch()
        until(lambda:snapshot()['network']['devices'])
        current=snapshot()['network']['devices'][0]['current']
        assert current['known'] and not current['supported'],current
        assert apply(body)[0]==409
        assert nm_state()['events'].count('checkpoint')==count
        print('PASS 802.1X is read-only before trial; ordinary Ethernet MTU survives trial and save',flush=True)

        network_faults(multiAddress=True)
        app.terminate();app.wait(timeout=6)
        app=launch()
        until(lambda:snapshot()['network']['devices'])
        current=snapshot()['network']['devices'][0]['current']
        assert current['known'] and not current['supported'] and '多个 IPv4 地址' in current['unsupportedReason']
        assert apply(body)[0]==409
        assert nm_state()['events'].count('checkpoint')==count
        network_faults()
        app.terminate();app.wait(timeout=6)
        app=launch()
        until(lambda:snapshot()['network']['devices'])
        print('PASS stale form, fresh NM version check, idempotent submit and multi-address protection',flush=True)

        # The checkpoint must remain usable when NetworkManager rejects durable storage.
        network_faults(saveFailure=True,watchdogMs=4500)
        until(lambda:apply(body)[0]==200)
        pending=confirmable()
        until(lambda:request('/api/settings/network/confirm',{'actionId':pending['actionId']})[0]==200)
        until(lambda:nm_state()['events'][-2:]==['save-failed','rollback'])
        assert not nm_state()['active'] and not nm_state()['saved']
        assert snapshot()['network']['phase']=='error'
        assert '已撤销' in snapshot()['network']['message']
        settle_config()

        network_faults(rollbackFailure=True,watchdogMs=4500)
        until(lambda:apply(body)[0]==200)
        pending=confirmable()
        until(lambda:request('/api/settings/network/cancel',{'actionId':pending['actionId']})[0]==200)
        until(lambda:snapshot()['network']['phase']=='error')
        assert nm_state()['events'][-1]=='rollback-failed' and nm_state()['active']
        assert '未能恢复原配置' in snapshot()['network']['message']
        settle_config()
        print('PASS disk-error rollback retains the checkpoint and device rollback errors are reported',flush=True)

        for saved, expired in ((False,False),(True,False),(True,True)):
            network_faults(watchdogMs=2200 if expired else 6000,
                           **({'holdAfterSave':True} if saved else {'holdBeforeSave':True}))
            until(lambda:apply(wifi_body)[0]==200)
            pending=confirmable()
            assert pending['actionId'] and pending['requestId']
            until(lambda:request('/api/settings/network/confirm',{'actionId':pending['actionId']})[0]==200)
            until(lambda:nm_state()['events'][-1]==('save' if saved else 'save-held'))
            assert 'fixture-password' not in (home/'settings.json.network').read_text()
            assert nm_state()['checkpoint']
            app.terminate();app.wait(timeout=6)
            if expired:
                until(lambda:nm_state()['events'][-1]=='auto-rollback')
            app=launch()
            result=until(lambda:(s:=snapshot()['network'])['phase']==('saved' if saved and not expired else 'error') and s)
            assert result['actionId']==pending['actionId'] and result['requestId']==pending['requestId'],result
            assert nm_state()['events'][-1]==('auto-rollback' if expired else 'confirm' if saved else 'rollback')
            assert bool(nm_state()['active'])==(saved and not expired)
            if expired:
                assert '当前连接未使用' in result['message'],result
            until(lambda:not (home/'settings.json.network').exists())
            settle_config()
        print('PASS confirmation recovery checks persisted profile across gateway restart without storing Wi-Fi credentials',flush=True)

        for rejects,watchdog,expected in [(1,6000,'saved'),(20,2400,'error')]:
            network_faults(rejectDestroy=rejects,watchdogMs=watchdog)
            until(lambda:apply(body)[0]==200)
            pending=confirmable()
            until(lambda:request('/api/settings/network/confirm',{'actionId':pending['actionId']})[0]==200)
            until(lambda:nm_state()['destroyAttempts']==1)
            assert snapshot()['network']['phase']=='applying'
            assert (home/'settings.json.network').exists()
            until(lambda:snapshot()['network']['phase']==expected)
            assert nm_state()['saved'] and not nm_state()['checkpoint']
            assert bool(nm_state()['active'])==(expected=='saved')
            until(lambda:not (home/'settings.json.network').exists())
            settle_config()
        network_faults(effectiveUuid='00000000-0000-4000-8000-000000000007')
        until(lambda:apply(body)[0]==200)
        pending=confirmable()
        until(lambda:request('/api/settings/network/confirm',{'actionId':pending['actionId']})[0]==200)
        until(lambda:snapshot()['network']['phase']=='error')
        assert nm_state()['saved'] and not nm_state()['checkpoint']
        settle_config()
        print('PASS transient checkpoint errors retry; expired or superseded connections never report saved and active',flush=True)

        network_faults(watchdogMs=5000)
        until(lambda:apply(body)[0]==200)
        old_action=confirmable()['actionId']
        until(lambda:request('/api/settings/network/cancel',{'actionId':old_action})[0]==200)
        settle_config()
        app.terminate();app.wait(timeout=6)
        app=launch()
        until(lambda:snapshot()['network']['devices'])
        until(lambda:apply(body)[0]==200)
        pending=confirmable()
        assert old_action!=pending['actionId']
        assert request('/api/settings/network/confirm',{'actionId':old_action})[0]==409
        assert request('/api/settings/network/cancel',{'actionId':old_action})[0]==409
        until(lambda:request('/api/settings/network/cancel',{'actionId':pending['actionId']})[0]==200)
        settle_config()

        profile=until(lambda:snapshot()['platform']['hotspot']['profiles'])[0]['uuid']
        code,saved=request('/api/settings/rescue',{'revision':0,'enabled':False,'profile':profile,'delay':90})
        assert code==200,(code,saved)
        network_faults(hotspotState=1)
        revision=snapshot()['recovery']['rescue']['revision']
        until(lambda:request('/api/settings/hotspot/start',{'revision':revision,'profile':profile})[0]==200)
        hotspot=until(lambda:(h:=snapshot()['platform']['hotspot'])['message']=='热点正在启动，等待接口激活。' and h)
        assert not hotspot['active']
        network_faults()
        until(lambda:snapshot()['platform']['hotspot']['active'])
        print('PASS old transaction cannot mutate a new operation after restart, hotspot waits for ACTIVATED',flush=True)

        # An unconfirmed change rolls back even if the HTTP process dies.
        settle_config()
        count=nm_state()['events'].count('auto-rollback')
        until(lambda:apply({'interface':'eth-test','method':'auto'})[0]==200)
        until(lambda:snapshot()['network']['canConfirm'])
        app.terminate(); app.wait(timeout=6)
        until(lambda:nm_state()['events'].count('auto-rollback')>count)
        assert not json.loads(nm_log.read_text())['active']
        print('PASS private-bus DHCP/static/DNS serialization, AP/RNDIS protection, explicit confirmation, and daemon rollback after web shutdown',flush=True)
        network_faults(offline=True)
        app=launch()
        def offline_current():
            return next((d['current'] for d in snapshot()['network']['devices'] if d['name']=='eth1'), None)
        current=until(offline_current)
        assert current['offline'] and current['known'] and current['supported'],current
        assert (current['profile'],current['address'],current['prefix'])==('primary','192.168.88.222',24)
        checkpoints=nm_state()['events'].count('checkpoint')
        change={'interface':'eth1','method':'manual','purpose':'internet','address':'192.168.88.223','prefix':24,'gateway':'192.168.88.1'}
        submission=apply_body(change)
        assert request('/api/settings/network/apply',submission)[0]==200
        saved=settle_config()
        assert saved['phase']=='saved' and saved['offline'] and not saved['canConfirm'],saved
        assert offline_current()['address']==change['address']
        assert request('/api/settings/network/apply',submission)[0]==200
        assert nm_state()['events'].count('offline-update')==1
        network_faults(offline=True,externalAddress='192.168.88.225')
        assert apply(change)[0]==200
        assert settle_config()['phase']=='error' and offline_current()['address']=='192.168.88.225'
        network_faults(offline=True,carrier=True)
        assert apply(change)[0]==200
        assert settle_config()['phase']=='error' and nm_state()['events'].count('offline-update')==1
        network_faults(offline=True,noProfile=True)
        until(lambda:request('/api/settings/network/refresh',{'interface':'eth1'})[0]==200)
        until(lambda: (c:=offline_current()) and c.get('offline') and c['known'] and not c['profile'])
        assert apply(change)[0]==200 and settle_config()['phase']=='saved'
        assert nm_state()['events'].count('offline-add')==1 and nm_state()['events'].count('checkpoint')==checkpoints
        print('PASS unplugged Ethernet profile priority, durable update/add, stale edit, cable race, request replay and no activation',flush=True)
        network_faults(station=True)
        app.terminate();app.wait(timeout=6);app=launch()
        def station():
            return next((d for d in snapshot()['network']['devices'] if d['name']=='wlan0'),{})
        until(lambda:station().get('canDisconnect'))
        route='/api/settings/network/disconnect'
        cmd=apply_body({'interface':'wlan0'})
        for iface in ('p2p0','eth-test','usb1'):
            assert request(route,{**cmd,'interface':iface})[0]==409
        assert request(route,cmd,auth=False)[0]==401 and request(route,cmd,setup=False)[0]==403
        assert request(route,{**cmd,'baseRevision':'stale'})[0]==409
        network_faults(station=True,stationId=8)
        until(lambda:request(route,cmd)[0]==200)
        assert settle_config()['phase']=='error' and 'wifi-disconnect' not in nm_state()['events']
        cmd=apply_body({'interface':'wlan0'})
        network_faults(station=True,stationId=8,stationMode=3)
        assert request(route,cmd)[0]==200 and settle_config()['phase']=='error'
        assert 'wifi-disconnect' not in nm_state()['events']
        network_faults(station=True)
        until(lambda:request('/api/settings/network/refresh',{'interface':'eth-test'})[0]==200)
        until(lambda:station().get('canDisconnect'))
        cmd=apply_body({'interface':'wlan0'})
        assert request(route,cmd)[0]==200
        result=settle_config()
        assert result['phase']=='saved' and result['disconnect'] and not result['canConfirm']
        assert station()['state']==30 and not station().get('canDisconnect')
        assert request(route,cmd)[0]==200 and nm_state()['events'].count('wifi-disconnect')==1
        assert nm_state()['events'].count('checkpoint')==checkpoints
        assert until(lambda:apply({'interface':'wlan0','ssid':'Fixture Wi-Fi','method':'auto','open':True})[0]==200)
        pending=confirmable()
        until(lambda:request('/api/settings/network/confirm',{'actionId':pending['actionId']})[0]==200)
        assert settle_config()['phase']=='saved' and station()['canDisconnect']
        print('PASS Wi-Fi client disconnect, hotspot and stale-connection protection, idempotence and manual reconnect',flush=True)
    except BaseException:
        log.flush(); log.seek(0); print(log.read()[-6000:]); raise
    finally:
        for proc in reversed(processes):
            if proc.poll() is None:
                proc.terminate()
                try: proc.wait(timeout=8)
                except subprocess.TimeoutExpired: proc.kill(); proc.wait()
        log.close()
