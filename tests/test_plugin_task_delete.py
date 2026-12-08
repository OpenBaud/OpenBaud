"""Confirmed task deletion, retained references, real acquisition and durable cleanup."""
import contextlib,http.client,json,os,signal,socket,subprocess,tempfile,time
from pathlib import Path
from test_plugin_creation import Meter
from test_plugin_lifecycle import create_registry_cli

ROOT=Path(__file__).resolve().parents[1]

def main():
    with contextlib.ExitStack() as stack:
        home=Path(stack.enter_context(tempfile.TemporaryDirectory(prefix='task-delete-',dir=ROOT/'.build')))
        (home/'.codex').mkdir();(home/'.codex/config.toml').write_text('approval_policy = "never"\nsandbox_mode = "read-only"\n')
        peer=ROOT/'tests/fake_codex.py';peer.chmod(0o755)
        with socket.socket() as sock:sock.bind(('127.0.0.1',0));port=sock.getsockname()[1]
        env=dict(os.environ,HOME=str(home),CODEX_HOME=str(home/'.codex'),GW_PLUGIN_USER_HOME=str(home),
            GW_PLUGIN_HOME=str(home/'plugins'),GW_UPLOAD_DIR=str(home/'uploads'),GW_PLUGIN_SDK=str(ROOT/'sdk'),
            GW_PERMISSIONS_PATH=str(home/'permissions.json'),GW_PLUGIN_URL='http://127.0.0.1:%d/api/plugins'%port,
            GW_CODEX_BIN=create_registry_cli(home),GW_TOKEN='delete-fixture',FAKE_MODE='plugin_context',FAKE_STATE=str(home/'peer'))
        log=(home/'log').open('w+');stack.callback(log.close);process=None
        def request(path,body=None,expected=200,setup=True):
            conn=http.client.HTTPConnection('127.0.0.1',port,timeout=15)
            try:
                raw=body if isinstance(body,bytes) else None if body is None else json.dumps(body).encode()
                headers={'X-GW-Token':'delete-fixture','Content-Type':'application/json'}
                if setup:headers['X-GW-Setup']='1'
                conn.request('GET' if body is None else 'POST',path,raw,headers);response=conn.getresponse();data=json.loads(response.read())
                assert response.status==expected,(path,response.status,data);return data
            finally:conn.close()
        def action(action,expected=200,**kw):return request('/api/plugins',dict(action=action,**kw),expected)
        def start():
            nonlocal process
            process=subprocess.Popen([str(ROOT/'tests/event_fixture'),str(port),str(peer),str(home)],env=env,stdout=log,stderr=log)
            deadline=time.monotonic()+15
            while True:
                try:
                    if request('/api/status')['conn']['state']=='ready':return
                except OSError:pass
                assert process.poll() is None and time.monotonic()<deadline;time.sleep(.02)
        def stop():
            if process and process.poll() is None:process.send_signal(signal.SIGTERM);process.wait(timeout=15);assert process.returncode==0
        stack.callback(stop);start()
        counter=0
        def create(**kw):
            nonlocal counter
            counter+=1;return action('task.create',requestId='delete-%d'%counter,protocol=kw.pop('protocol','custom'),goal=kw.pop('goal','Keep a task'),**kw)
        def delete(task,**kw):return action('task.delete',id=task['id'],confirm=True,**kw)
        def bind(task):
            tid=request('/api/threads',dict(pluginTaskId=task['id']))['thread']['id'];action('task.update',id=task['id'],threadId=tid);return tid
        task=create();workspace=Path(task['workspace']);(workspace/'source.c').write_text('owned source')
        outside=home/'outside';outside.mkdir();(outside/'keep.txt').write_text('external original');(workspace/'link').symlink_to(outside,target_is_directory=True)
        action('task.delete',id=task['id'],expected=400)
        request('/api/plugins',dict(action='task.delete',id=task['id'],confirm=True),403,setup=False)
        action('task.delete',id='../outside',confirm=True,expected=400)
        assert workspace.exists();delete(task);assert not workspace.exists() and (outside/'keep.txt').read_text()=='external original'
        assert delete(task)['ok'];action('task.get',id=task['id'],expected=404)
        print('PASS explicit confirmation and setup protection; idempotent task deletion removes only its private unreferenced workspace and never follows external links',flush=True)

        failing=create();path=home/'plugins/state.json.tmp';path.symlink_to(outside/'keep.txt')
        delete(failing,expected=503);assert action('task.get',id=failing['id'])['id']==failing['id'] and Path(failing['workspace']).exists()
        assert (outside/'keep.txt').read_text()=='external original';path.unlink();delete(failing)
        print('PASS failed registry persistence preserves the task and files and can be retried',flush=True)

        build=create();directory=Path(build['workspace'])/'plugin';directory.mkdir()
        operation=action('task.operation',directory=str(directory),stage='build')['operation']
        delete(build,expected=409);assert Path(build['workspace']).exists()
        action('task.operation',directory=str(directory),stage='build',operation=operation,success=False);delete(build)
        running=create();tid=bind(running);request('/api/threads/'+tid+'/turns',dict(text='hold-for-task-delete'))
        deadline=time.monotonic()+2
        while request('/api/status')['conn']['state']!='turn_running':assert time.monotonic()<deadline;time.sleep(.01)
        delete(running,expected=409);request('/api/threads/'+tid+'/interrupt',{})
        deadline=time.monotonic()+3
        while request('/api/status')['conn']['state']!='ready':assert time.monotonic()<deadline;time.sleep(.02)
        delete(running,expected=409);request('/api/threads/'+tid+'/delete',dict(confirm=True))
        print('PASS active build and real connector turns block task deletion; idle creation can be deleted without stopping device instances',flush=True)

        material=b'shared original document';ref=request('/api/uploads',dict(name='shared.txt',size=len(material),mime='text/plain'))['id']
        request('/api/uploads/'+ref+'/0',material);request('/api/uploads/'+ref+'/complete',{})
        meter=Meter();stack.callback(meter.close)
        installed=create(protocol='modbus-tcp',goal='Collect every 0.1 seconds',answers={'address':'127.0.0.1:'+str(meter.port)},attachments=[ref])
        installed=action('native.prepare',taskId=installed['id'],definition={'points':[dict(key='temperature',name='Temperature',function=3,address=0,type='float32',byteOrder='ABCD')]})
        installed=action('task.activate',id=installed['id'],revision=installed['setup']['revision'],config=installed['setup']['config'],start=True)
        thread=bind(installed);workspace=Path(installed['workspace']);(workspace/'source.c').write_text('retained source');(workspace/'build').mkdir();(workspace/'build/temp.o').write_bytes(b'cache')
        before=action('list');reads=meter.reads;delete(installed,expected=409)
        ownership=request('/api/library',dict(action='detail',id=ref))['references'];assert any(r['owner']==thread for r in ownership)
        request('/api/threads/'+thread+'/delete',dict(confirm=True));after=action('list')
        assert workspace.is_dir() and not (workspace/'task.json').exists()
        assert after['plugins']==before['plugins'] and after['instances']==before['instances']
        assert not any(t['id']==installed['id'] for t in after['tasks']) and not (workspace/'task.json').exists()
        assert (workspace/'source.c').read_text()=='retained source' and not (workspace/'build').exists()
        action('task.get',id=installed['id'],expected=404)
        library=request('/api/library',dict(action='detail',id=ref));assert not any(r['kind']=='thread' and r['owner']==thread for r in library['references'])
        assert not any(r['kind']=='task' and r['owner']==installed['id'] for r in library['references'])
        deadline=time.monotonic()+5
        while meter.reads<=reads:assert time.monotonic()<deadline;time.sleep(.02)
        print('PASS installed plugin, device config and real loopback collection survive task deletion; history, shared document and referenced source remain while build cache and task metadata are removed',flush=True)

        stop();start();assert not any(t['id']==installed['id'] for t in action('list')['tasks'])
        action('task.get',id=installed['id'],expected=404)
        assert any(f['id']==ref for f in request('/api/library')['files'])
        action('instance.stop',id=installed['setup']['instanceId']);action('instance.remove',id=installed['setup']['instanceId']);action('uninstall',id=installed['plugin'])
        request('/api/threads',dict(pluginTaskId=running['id']),expected=404)
        action('refresh');assert not workspace.exists()
        assert any(f['id']==ref for f in request('/api/library')['files'])
        print('PASS deleted conversation stays deleted after restart; workspace is reclaimed after its remaining conversation/plugin/device references are released and original library files remain',flush=True)

        tasks=[create() for _ in range(64-len(action('list')['tasks']))]
        action('task.create',requestId='at-limit',protocol='custom',goal='Limit',expected=429)
        delete(tasks[-1]);replacement=create();assert action('task.get',id=replacement['id'])['id']==replacement['id']
        print('PASS deleting a creation task frees its slot so the 64-task limit does not prevent new work',flush=True)

if __name__=='__main__':main()
