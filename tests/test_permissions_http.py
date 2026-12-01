"""Permission and access-token changes using temporary files and loopback HTTP."""
import http.client, json, os, shlex, socket, stat, subprocess, tempfile, time
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix='gw-permissions-http-') as name:
    root=Path(name);settings=root/'settings.json';path=root/'permissions.json'
    auth_file=root/'auth.env';auth_fault=root/'auth-sync-fault'
    old_token='permission-fixture'
    auth_file.write_text('# private fixture\nGW_TOKEN="permission-fixture"\nOTHER=retained\n')
    auth_file.chmod(0o600)
    env=dict(os.environ, HOME=name,CODEX_HOME=name,GW_SETTINGS_PATH=str(settings),GW_PERMISSIONS_PATH=str(path),
             GW_TOKEN=old_token,GW_UPLOAD_DIR=str(root/'uploads'),GW_DISABLE_NETWORK_SETUP='1',
             GW_RNDIS_CONFIG=str(root/'rndis.ini'),GW_NTP_CONFIG=str(root/'ntp.conf'))
    interposer=root/'slow_fs.so';marker=root/'permission-sync-fault'
    subprocess.run(['cc','-shared','-fPIC','-o',str(interposer),str(ROOT/'tests/slow_fs.c'),'-ldl','-pthread'],check=True)
    env.update(LD_PRELOAD=str(interposer),GW_FAIL_PERMISSION_DIRSYNC=str(marker),GW_AUTH_FILE=str(auth_file),
               GW_FAIL_RECOVERY_DIRSYNC=str(auth_fault))
    with socket.socket() as sock:sock.bind(('127.0.0.1',0));port=sock.getsockname()[1]
    log=(root/'gateway.log').open('w')
    def launch():
        p=subprocess.Popen([str(ROOT/'tests/event_fixture'),str(port),str(root/'missing-codex'),name],env=env,stdout=log,stderr=log)
        end=time.monotonic()+8
        while time.monotonic()<end:
            try:
                if call('/api/settings',token=env['GW_TOKEN'])[0]==200:return p
            except OSError:pass
            time.sleep(.05)
        p.terminate();p.wait(timeout=5);raise AssertionError('fixture did not start')
    def call(url,body=None,setup=True,auth=True,token=old_token):
        c=http.client.HTTPConnection('127.0.0.1',port,timeout=5)
        h={'Content-Type':'application/json'}
        if setup:h['X-GW-Setup']='1'
        if auth:h['X-GW-Token']=token
        try:
            c.request('GET' if body is None else 'POST',url,None if body is None else json.dumps(body),h)
            r=c.getresponse();return r.status,json.loads(r.read())
        finally:c.close()
    p=launch()
    try:
        initial=call('/api/settings')[1]['permissions'];assert initial['configured'] is False and initial['revision']==0 and not path.exists()
        body={'revision':0,'sandbox':'workspace-write','approvalPolicy':'on-request','networkAccess':False}
        assert call('/api/settings/permissions',body,auth=False)[0]==401
        assert call('/api/settings/permissions',body,setup=False)[0]==403
        assert call('/api/settings/permissions',{**body,'approvalPolicy':'on-failure'})[0]==400
        assert call('/api/settings/permissions',{**body,'networkAccess':'false'})[0]==400
        marker.touch()
        assert call('/api/settings/permissions',body)[0]==507
        assert not marker.exists() and not path.exists() and call('/api/settings')[1]['permissions']['revision']==0
        code,result=call('/api/settings/permissions',body);assert code==200 and result['revision']==1 and result['restartQueued']
        assert not settings.exists() and stat.S_IMODE(path.stat().st_mode)==0o600
        assert call('/api/settings/permissions',body)[0]==409
    finally:p.terminate();p.wait(timeout=6)
    p=launch()
    try:
        s=call('/api/settings')[1]['permissions'];assert s['revision']==1 and s['sandbox']=='workspace-write'
        full={**body,'revision':1,'sandbox':'danger-full-access','approvalPolicy':'never','networkAccess':True}
        assert call('/api/settings/permissions',full)[0]==400
        original=path.read_bytes()
        marker.touch()
        assert call('/api/settings/permissions',{**full,'confirmFullAccess':True})[0]==507
        assert not marker.exists() and path.read_bytes()==original
        assert call('/api/settings')[1]['permissions']['revision']==1
        assert call('/api/settings/permissions',{**full,'confirmFullAccess':True})[0]==200
    finally:p.terminate();p.wait(timeout=6)
    print('PASS permission setup, auth/CSRF guards, durable save and rollback for missing and existing files')

    p=launch()
    try:
        endpoint='/api/settings/access-token'
        new_token='fixture-"new\\#token'
        change={'currentToken':old_token,'newToken':new_token}
        previous=auth_file.read_bytes()
        assert call(endpoint,change,auth=False)[0]==401
        assert call(endpoint,change,setup=False)[0]==403
        assert call(endpoint,{**change,'currentToken':'wrong'})[0]==403
        assert call(endpoint,{**change,'newToken':'invalid token'})[0]==400
        assert auth_file.read_bytes()==previous
        auth_fault.touch()
        assert call(endpoint,change)[0]==507
        assert not auth_fault.exists() and auth_file.read_bytes()==previous
        assert call('/api/status')[0]==200 and call('/api/status',token=new_token)[0]==401

        ticket=call('/api/events/ticket',{})[1]['ticket']
        unused=call('/api/events/ticket',{})[1]['ticket']
        stream=http.client.HTTPConnection('127.0.0.1',port,timeout=5)
        try:
            stream.request('GET','/api/events?ticket='+ticket)
            events=stream.getresponse()
            assert events.status==200 and events.readline()
            assert call(endpoint,change)==(200,{'changed':True})
            events.read()  # The previous stream reaches EOF when the new token is installed.
        finally:stream.close()
        assert p.poll() is None
        assert call('/api/events?ticket='+unused,auth=False)[0]==401
        assert call('/api/status')[0]==401 and call('/api/status',token=new_token)[0]==200
        saved=auth_file.read_text().splitlines()
        assert saved[0]=='# private fixture' and saved[2]=='OTHER=retained'
        active=shlex.split(saved[1])[0].split('=',1)[1]
        assert active==new_token and stat.S_IMODE(auth_file.stat().st_mode)==0o600
    finally:p.terminate();p.wait(timeout=6)
    env['GW_TOKEN']=active
    p=launch()
    try:
        assert call('/api/status',token=new_token)[0]==200 and call('/api/status')[0]==401
    finally:p.terminate();p.wait(timeout=6);log.close()
    print('PASS access-token rotation, file rollback, live API/SSE revocation and persistence across service restart')
