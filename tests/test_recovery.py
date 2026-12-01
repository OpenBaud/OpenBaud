"""Recovery protocol, persistence and installer rollback on PRIVATE files/bus only."""
import hashlib
import http.client
import io
import json
import os
from pathlib import Path
import platform
import shutil
import socket
import stat
import subprocess
import tarfile
import tempfile
import time

ROOT=Path(__file__).resolve().parents[1]
def until(fn,timeout=8):
    end=time.monotonic()+timeout
    while time.monotonic()<end:
        try:
            result=fn()
            if result:return result
        except (OSError,http.client.HTTPException,json.JSONDecodeError):pass
        time.sleep(.03)
    raise AssertionError('Timed out waiting for recovery condition')

with tempfile.TemporaryDirectory(prefix='gw-recovery-') as temporary:
    home=Path(temporary);children=[];log=(home/'server.log').open('w+')
    (home/'config.toml').write_text('model="fixture"\n')
    (home/'rndis.ini').write_text('APN=original\nUSER=old\nPASS=secret-apn-original\nAUTH=2\n')
    (home/'ntp.conf').write_text('driftfile /tmp/example.drift\npool old.invalid iburst\nrestrict default nomodify noquery\n')
    original=(home/'rndis.ini').read_bytes()
    interposer=home/'slow_fs.so'; marker=home/'recovery-sync-fault'; faults=home/'faults.json'
    subprocess.run(['cc','-shared','-fPIC','-o',str(interposer),str(ROOT/'tests/slow_fs.c'),'-ldl','-pthread'],check=True)
    try:
        bus=subprocess.Popen(['dbus-daemon','--session','--nofork','--print-address=1'],stdout=subprocess.PIPE,text=True);children.append(bus)
        address=bus.stdout.readline().strip();assert '/run/dbus/system_bus_socket' not in address
        env=dict(os.environ,CODEX_HOME=temporary,GW_SETTINGS_PATH=str(home/'settings.json'),GW_RECOVERY_PATH=str(home/'recovery.json'),
                 GW_RNDIS_CONFIG=str(home/'rndis.ini'),GW_NTP_CONFIG=str(home/'ntp.conf'),GW_CODEX_BIN=str(home/'codex'),
                 GW_UPLOAD_DIR=str(home/'uploads'),GW_DBUS_ADDRESS=address,GW_TEST_DBUS_ADDRESS=address,GW_TEST_NM_LOG=str(home/'network.json'),GW_TOKEN='fixture-only-token')
        env.update(GW_TEST_NM_FAULTS=str(faults),GW_FAIL_RECOVERY_DIRSYNC=str(marker))
        confirm_fault=home/'fail-apn-parent-sync'
        env.update(GW_PERMISSIONS_PATH=str(home/'permissions.json'),GW_FAIL_PERMISSION_DIRSYNC=str(confirm_fault),
                   GW_TEST_APP_STORAGE=str(home))
        env.pop('GW_DISABLE_NETWORK_SETUP',None)
        nm=subprocess.Popen(['python3',str(ROOT/'tests/fake_network_manager.py')],env=env,stdout=log,stderr=log);children.append(nm)
        until(lambda:(home/'network.json').exists())
        with socket.socket() as sock:sock.bind(('127.0.0.1',0));port=sock.getsockname()[1]
        def launch():
            child=subprocess.Popen([str(ROOT/'tests/event_fixture'),str(port),str(home/'codex'),temporary],
                                   env=dict(env,LD_PRELOAD=str(interposer)),stdout=log,stderr=log)
            children.append(child);return child
        app=launch()
        def req(path,body=None,setup=True):
            connection=http.client.HTTPConnection('127.0.0.1',port,timeout=4)
            headers={'X-GW-Token':'fixture-only-token','Content-Type':'application/json'}
            if setup:headers['X-GW-Setup']='1'
            raw=json.dumps(body).encode() if isinstance(body,dict) else body
            try:
                connection.request('GET' if raw is None else 'POST','/api/'+path,raw,headers)
                res=connection.getresponse();return res.status,json.loads(res.read())
            finally:connection.close()
        def snap():return req('settings')[1]
        def post(path,body,expected=200):
            code,data=req('settings/'+path,body);assert code==expected,(path,code,data);return data
        until(lambda:req('status')[0]==200)
        until(lambda:snap()['platform']['time']['ntpAvailable'] and snap()['platform']['hotspot']['profiles'])
        assert snap()['codex']['serviceMessage'] and not snap()['installer']['installed']
        for endpoint in ('apn/apply','proxy','ntp','time/sync','rescue','hotspot/start','codex/upload'):
            assert req('settings/'+endpoint,{},setup=False)[0]==403
        assert 'secret-apn-original' not in json.dumps(snap())
        a=snap()['recovery']['apn'];body={'revision':a['revision'],'apn':'carrier','username':'user','password':'new-apn-secret','auth':3}
        post('apn/apply',{**body,'apn':'x\"\rAT+CFUN=1,1'},400)
        applied=post('apn/apply',body)['apn'];assert applied['pending'] and applied['passwordSet'] and applied['auth']==3
        assert stat.S_IMODE((home/'rndis.ini').stat().st_mode)==0o600
        post('apn/confirm',{'actionId':applied['actionId']+1},409)
        post('apn/cancel',{'actionId':applied['actionId']});assert (home/'rndis.ini').read_bytes()==original
        a=snap()['recovery']['apn'];applied=post('apn/apply',{**body,'revision':a['revision']})['apn']
        post('apn/confirm',{'actionId':applied['actionId']});assert not (home/'rndis.ini.gw-pending').exists()
        kept=(home/'rndis.ini').read_bytes();a=snap()['recovery']['apn']
        post('apn/apply',{**body,'revision':a['revision'],'apn':'unconfirmed'})
        app.terminate();app.wait(timeout=8);app=launch();until(lambda:req('status')[0]==200)
        assert (home/'rndis.ini').read_bytes()==kept and not snap()['recovery']['apn']['pending']
        print('PASS APN validation, secret redaction, 0600 atomic save, confirm/cancel and restart rollback',flush=True)

        trial=post('apn/apply',{**body,'revision':snap()['recovery']['apn']['revision'],'apn':'failed-confirm'})['apn']
        confirm_fault.touch()
        post('apn/confirm',{'actionId':trial['actionId']},507)
        receipt=home/'rndis.ini.gw-pending'
        assert not confirm_fault.exists() and receipt.read_text().strip()==str(trial['actionId'])
        assert snap()['recovery']['apn']['pending']
        app.terminate();app.wait(timeout=8);app=launch();until(lambda:req('status')[0]==200)
        assert (home/'rndis.ini').read_bytes()==kept and not snap()['recovery']['apn']['pending']
        trial=post('apn/apply',{**body,'revision':snap()['recovery']['apn']['revision'],'apn':'confirmed-before-cleanup'})['apn']
        new_config=(home/'rndis.ini').read_bytes()
        app.terminate();app.wait(timeout=8)
        receipt.write_text('confirmed\n')
        app=launch();until(lambda:req('status')[0]==200)
        assert (home/'rndis.ini').read_bytes()==new_config and not receipt.exists()
        assert not snap()['recovery']['apn']['pending']
        app.terminate();app.wait(timeout=8)
        receipt.symlink_to(home, target_is_directory=True)
        app=launch();until(lambda:snap()['recovery']['apn']['pending'])
        assert (home/'rndis.ini').read_bytes()==new_config
        # Present a readable committed receipt after the simulated storage fault.
        committed=home/'committed-record'
        committed.write_text('confirmed\n')
        committed.replace(receipt)
        until(lambda:not snap()['recovery']['apn']['pending'])
        assert (home/'rndis.ini').read_bytes()==new_config and not receipt.exists()
        trial=post('apn/apply',{**body,'revision':snap()['recovery']['apn']['revision'],'apn':'uncertain-confirm'})['apn']
        Path(str(receipt)+'.fail-sync').touch()
        Path(str(receipt)+'.fail-restore').touch()
        post('apn/confirm',{'actionId':trial['actionId']},503)
        until(lambda:not snap()['recovery']['apn']['pending'])
        assert snap()['recovery']['apn']['apn']=='uncertain-confirm' and not receipt.exists()
        kept=(home/'rndis.ini').read_bytes()
        print('PASS failed APN confirmation restarts on the prior APN; durable confirmation survives interrupted cleanup',flush=True)

        a=snap()['recovery']['apn']
        applied=post('apn/apply',{**body,'revision':a['revision'],'apn':'awaiting-rollback'})['apn']
        app.terminate();app.wait(timeout=8)
        backup=home/'rndis.ini.gw-prev'; hidden=home/'unavailable-backup'
        backup.rename(hidden)
        app=launch();until(lambda:req('status')[0]==200)
        a=snap()['recovery']['apn']
        assert a['pending'] and a['actionId']==applied['actionId'] and a['remainingSec']==0
        post('apn/apply',{**body,'revision':a['revision']},409)
        post('apn/confirm',{'actionId':a['actionId']},409)
        assert hidden.read_bytes()==kept and not backup.exists()
        hidden.rename(backup)
        until(lambda:not snap()['recovery']['apn']['pending'])
        assert (home/'rndis.ini').read_bytes()==kept
        print('PASS failed startup rollback preserves the pending APN and recovers when the original backup returns',flush=True)

        proxy={'revision':0,'mode':'manual','server':'http://127.0.0.1:9999','username':'u@name','password':'proxy-pass:@','noProxy':'localhost,127.0.0.1,::1'}
        post('proxy',{**proxy,'server':'http://secret@host:9'},400)
        out=post('proxy',proxy);assert out['proxy']['passwordSet'] and 'proxy-pass' not in json.dumps(out)
        post('proxy',proxy,409);assert stat.S_IMODE((home/'recovery.json').stat().st_mode)==0o600
        policy=(home/'recovery.json').read_bytes()
        marker.touch()
        post('proxy',{**proxy,'revision':out['proxy']['revision'],'mode':'direct'},507)
        assert not marker.exists() and (home/'recovery.json').read_bytes()==policy
        assert snap()['recovery']['proxy']==out['proxy']
        print('PASS proxy validation, redaction, revision conflict and separate secret storage',flush=True)

        until(lambda:snap()['platform']['time']['ntpAvailable'])
        until(lambda:req('settings/time/sync',{'epochMs':int(time.time()*1000)})[0]==200)
        until(lambda:not snap()['platform']['time']['busy'])
        events=json.loads((home/'network.json').read_text())['events'];assert events[-3:]==['stop-ntp','set-time','start-ntp'],events
        faults.write_text(json.dumps({'timeQueryAfterStop':True}))
        until(lambda:req('settings/time/sync',{'epochMs':int(time.time()*1000)})[0]==200)
        until(lambda:not snap()['platform']['time']['busy'])
        events=json.loads((home/'network.json').read_text())['events'];assert events[-2:]==['stop-ntp','start-ntp'],events
        assert snap()['platform']['time']['ntpRunning']
        faults.unlink()
        post('ntp',{'servers':'one.invalid, 192.0.2.123'})
        until(lambda:'restart-ntp' in json.loads((home/'network.json').read_text())['events'])
        text=(home/'ntp.conf').read_text();assert 'old.invalid' not in text and 'server one.invalid iburst' in text and 'restrict default nomodify noquery' in text
        marker.touch()
        post('ntp',{'servers':'rollback.invalid'},507)
        assert not marker.exists() and (home/'ntp.conf').read_text()==text
        assert snap()['recovery']['ntp']['servers']=='one.invalid, 192.0.2.123'
        post('ntp',{'servers':'host;restrict default ignore'},400)
        until(lambda:not snap()['platform']['time']['busy'])
        until(lambda:req('settings/time/auto',{'enabled':False})[0]==200);until(lambda:not snap()['platform']['time']['busy'])
        assert not json.loads((home/'network.json').read_text())['ntp']
        post('ntp',{'servers':'still-disabled.invalid'})
        until(lambda:'skip-restart-ntp' in json.loads((home/'network.json').read_text())['events'])
        until(lambda:'load-inactive-ntp' in json.loads((home/'network.json').read_text())['events'])
        assert not snap()['platform']['time']['ntpRunning']
        until(lambda:req('settings/time/auto',{'enabled':True})[0]==200)
        until(lambda:not snap()['platform']['time']['busy'])
        assert snap()['platform']['time']['ntpRunning']
        print('PASS stopped NTP remains stopped on save, can be enabled after discovery, and is restored after manual-sync failure',flush=True)
        print('PASS browser time waits for NTP stop, restores NTP, server persistence preserves restrictions, automatic mode uses systemd',flush=True)

        until(lambda:snap()['platform']['hotspot']['profiles'])
        profile=snap()['platform']['hotspot']['profiles'][0]
        assert profile['ssid']=='Fixture Rescue' and profile['address']=='192.0.2.1'
        post('rescue',{'revision':0,'enabled':True,'profile':'not-an-ap','delay':30},400)
        marker.touch()
        post('rescue',{'revision':0,'enabled':True,'profile':profile['uuid'],'delay':30},507)
        assert not marker.exists() and (home/'recovery.json').read_bytes()==policy
        assert snap()['recovery']['rescue']['revision']==0
        print('PASS directory fsync failure restores previous proxy, NTP and hotspot files and runtime settings',flush=True)
        post('rescue',{'revision':0,'enabled':True,'profile':profile['uuid'],'delay':30})
        saved=snap()['recovery']['rescue']
        activation_events=json.loads((home/'network.json').read_text())['events'].count('rescue-activate')
        for binding in ({'revision':saved['revision']-1,'profile':profile['uuid']},
                        {'revision':saved['revision'],'profile':'wrong-profile'},
                        {'revision':saved['revision']}, {'profile':profile['uuid']}):
            post('hotspot/start',binding,409)
        assert json.loads((home/'network.json').read_text())['events'].count('rescue-activate')==activation_events
        print('PASS hotspot activation rejects stale or mismatched saved targets without changing a connection',flush=True)
        since=time.monotonic();automatic=subprocess.Popen([str(ROOT/'tests/platform_fixture')],env=env,stdout=log,stderr=log);children.append(automatic)

        def package(binary,name=None):
            memory=io.BytesIO()
            with tarfile.open(fileobj=memory,mode='w:gz',format=tarfile.USTAR_FORMAT) as tar:
                data=Path(binary).read_bytes();info=tarfile.TarInfo(name or 'codex-'+platform.machine()+'-unknown-linux-musl');info.size=len(data);info.mode=0o755;tar.addfile(info,io.BytesIO(data))
            return memory.getvalue()
        def upload(data,version='1.0.0',digest=None):
            state=post('codex/upload',{'version':version,'size':len(data),'sha256':digest or hashlib.sha256(data).hexdigest()});sid=state['actionId']
            for offset in range(0,len(data),65536):
                code,_=req('settings/codex/'+str(sid)+'/'+str(offset),data[offset:offset+65536]);assert code==200
            return sid
        data=package(ROOT/'tests/installer_child')
        upload_request={'version':'1.0.0','size':len(data),'sha256':hashlib.sha256(data).hexdigest()}
        canceled=post('codex/upload',upload_request)['actionId']
        post('codex/cancel',{'actionId':canceled})
        sid=post('codex/upload',upload_request)['actionId']
        assert sid!=canceled
        assert req(f'settings/codex/{sid}/0',data[:512])[0]==200
        post('codex/cancel',{'actionId':canceled},409)
        post('codex/cancel',{},409)
        assert post('codex/upload',upload_request)['received']==512
        resumed=post('codex/upload',{**upload_request,'actionId':sid})
        assert resumed['received']==512 and resumed['actionId']==sid
        post('codex/upload',{**upload_request,'actionId':sid,'sha256':'b'*64},409)
        for offset in range(resumed['received'],len(data),65536):
            assert req(f'settings/codex/{sid}/{offset}',data[offset:offset+65536])[0]==200
        post('codex/cancel',{'actionId':sid})
        post('codex/upload',{**upload_request,'actionId':sid},409)
        print('PASS same-file upload resumes at committed offset and stale cancel/resume cannot affect another task',flush=True)
        sid=upload(data,digest='0'*64);post('codex/finish',{'actionId':sid},400);assert not (home/'codex').exists()
        sid=upload(data);post('codex/finish',{'actionId':sid})
        state=until(lambda:(s:=snap()['installer'])['phase'] in ('done','error') and s,15);assert state['phase']=='done',state
        assert snap()['codex']['version']=='1.0.0'
        old_hash=hashlib.sha256((home/'codex').read_bytes()).hexdigest()
        child_ids=[]
        for path in Path('/proc').glob('[0-9]*/stat'):
            try:
                fields=path.read_text().rsplit(')',1)[1].split()
                if int(fields[1])==app.pid:child_ids.append(int(path.parent.name))
            except (OSError,ValueError,IndexError):pass
        assert len(child_ids)==1
        child_env=dict(x.split(b'=',1) for x in Path('/proc/%d/environ'%child_ids[0]).read_bytes().split(b'\0') if b'=' in x)
        assert child_env[b'HTTPS_PROXY']==b'http://u%40name:proxy-pass%3A%40@127.0.0.1:9999'
        assert b'proxy-pass' not in Path('/proc/%d/cmdline'%child_ids[0]).read_bytes()
        print('PASS bounded offline upload, SHA-256 rejection, ELF install, native app-server handshake and child-only proxy environment',flush=True)
        until(lambda:json.loads((home/'network.json').read_text())['hotspot'],40)
        assert time.monotonic()-since>=29
        assert automatic.wait(timeout=20)==0 # LeakSanitizer adds a shutdown scan on the embedded target.
        before=json.loads((home/'network.json').read_text())['events'].count('rescue-activate')
        until(lambda:req('settings/hotspot/start',{'revision':saved['revision'],'profile':profile['uuid']})[0]==200)
        until(lambda:req('settings/hotspot/start',{})[0]==200)
        until(lambda:snap()['platform']['hotspot']['active'])
        assert json.loads((home/'network.json').read_text())['events'].count('rescue-activate')==before
        print('PASS sustained offline delay activates selected secure AP; immediate rescue preserves the active connection',flush=True)

        # Establish a distinct prior image so a failed candidate must preserve two versions.
        older=home/'prior-elf'
        older.write_bytes((home/'codex').read_bytes()+b'\nfixture prior image\n')
        older_hash=hashlib.sha256(older.read_bytes()).hexdigest()
        sid=upload(package(older));post('codex/finish',{'actionId':sid})
        assert until(lambda:snap()['installer']['phase']=='done',15)
        sid=upload(data);post('codex/finish',{'actionId':sid})
        assert until(lambda:snap()['installer']['phase']=='done',15)
        assert hashlib.sha256((home/'codex.gw-backup').read_bytes()).hexdigest()==older_hash
        # Concurrent timeout and bad upgrade: real monotonic deadlines, no clock changes.
        a=snap()['recovery']['apn'];pending=post('apn/apply',{**body,'revision':a['revision'],'apn':'timeout-trial'})['apn'];assert pending['remainingSec']>=119
        sid=upload(package('/bin/false'));post('codex/finish',{'actionId':sid})
        start=time.monotonic();worst=0
        while snap()['installer']['phase']!='error':
            tick=time.monotonic();assert req('status')[0]==200;worst=max(worst,time.monotonic()-tick)
            assert time.monotonic()-start<65;time.sleep(.1)
        assert hashlib.sha256((home/'codex').read_bytes()).hexdigest()==old_hash
        until(lambda:req('status')[1]['conn']['state']=='ready')
        assert worst<.7,worst
        assert hashlib.sha256((home/'codex.gw-backup').read_bytes()).hexdigest()==older_hash
        print('PASS failed candidate restores the active image and preserves the older rollback image (HTTP max %.3fs)'%worst,flush=True)
        post('codex/rollback',{});assert until(lambda:snap()['installer']['phase']=='done',15)
        assert hashlib.sha256((home/'codex').read_bytes()).hexdigest()==older_hash
        assert not (home/'codex.gw-new').exists() and not (home/'codex.gw-base').exists()
        sid=upload(data);post('codex/finish',{'actionId':sid})
        assert until(lambda:snap()['installer']['phase']=='done',15)
        assert '恢复上一个' not in snap()['installer']['message']
        until(lambda:not snap()['recovery']['apn']['pending'],90)
        assert (home/'rndis.ini').read_bytes()==kept
        print('PASS manual version rollback and APN 120-second automatic rollback with no browser confirmation',flush=True)
        app.terminate();app.wait(timeout=8)
        # Simulate interruption after rename: startup must restore before spawning.
        if not os.path.samefile(home/'codex',home/'codex.gw-backup'):shutil.copy2(home/'codex',home/'codex.gw-backup')
        shutil.copy2('/bin/false',home/'bad.new');os.replace(home/'bad.new',home/'codex');(home/'codex.gw-pending').write_text('old\n')
        app=launch();until(lambda:req('status')[0]==200);assert hashlib.sha256((home/'codex').read_bytes()).hexdigest()==old_hash
        assert not (home/'codex.gw-pending').exists() and snap()['recovery']['proxy']['passwordSet']
        print('PASS legacy interrupted binary replacement recovery and configuration persistence',flush=True)
        app.terminate();app.wait(timeout=8)
        # Simulate power loss after recording commit and before publishing the new rollback image.
        shutil.copy2(older,home/'codex.gw-base')
        (home/'codex.gw-pending').write_text('committed-old\n')
        app=launch();until(lambda:req('status')[1]['conn']['state']=='ready')
        assert hashlib.sha256((home/'codex').read_bytes()).hexdigest()==old_hash
        assert hashlib.sha256((home/'codex.gw-backup').read_bytes()).hexdigest()==older_hash
        assert not (home/'codex.gw-pending').exists() and not (home/'codex.gw-base').exists()
        app.terminate();app.wait(timeout=8)
        # An invalid journal is preserved and an untrusted executable cannot answer RPCs.
        (home/'codex.gw-pending').write_text('old')
        app=launch();until(lambda:req('status')[0]==200)
        assert snap()['installer']['recoveryRequired'] and req('status')[1]['conn']['state']=='dead'
        assert req('threads')[0]==503 and (home/'codex.gw-pending').read_text()=='old'
        assert hashlib.sha256((home/'codex').read_bytes()).hexdigest()==old_hash
        print('PASS committed journal replays backup promotion; malformed journal fails closed and preserves files',flush=True)
    except BaseException:
        log.flush();log.seek(0);print(log.read()[-6000:]);raise
    finally:
        for child in reversed(children):
            if child.poll() is None:
                child.terminate()
                try:child.wait(timeout=8)
                except subprocess.TimeoutExpired:child.kill();child.wait()
        log.close()
