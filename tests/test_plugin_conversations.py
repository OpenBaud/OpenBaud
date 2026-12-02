"""Delete/rebind real task conversations with an isolated peer and loopback meter."""
import http.client
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import tempfile
import time
from test_plugin_creation import Meter
from test_plugin_lifecycle import create_registry_cli

ROOT = Path(__file__).resolve().parents[1]


def main():
    with tempfile.TemporaryDirectory(prefix='plugin-conversations-', dir=ROOT / '.build') as name:
        home = Path(name)
        (home / '.codex').mkdir()
        (home / '.codex/config.toml').write_text('approval_policy = "never"\nsandbox_mode = "read-only"\n')
        peer = ROOT / 'tests/fake_codex.py'
        peer.chmod(0o755)
        with socket.socket() as sock:
            sock.bind(('127.0.0.1', 0))
            port = sock.getsockname()[1]
        env = dict(os.environ, HOME=name, CODEX_HOME=str(home / '.codex'),
                   GW_PLUGIN_USER_HOME=name, GW_PLUGIN_HOME=str(home / 'plugins'),
                   GW_UPLOAD_DIR=str(home / 'uploads'), GW_PLUGIN_SDK=str(ROOT / 'sdk'),
                   GW_PERMISSIONS_PATH=str(home / 'permissions.json'),
                   GW_PLUGIN_URL='http://127.0.0.1:%d/api/plugins' % port,
                   GW_CODEX_BIN=create_registry_cli(home), GW_TOKEN='conversation-fixture', FAKE_MODE='plugin_context', FAKE_STATE=str(home / 'peer'))
        log = (home / 'gateway.log').open('w+')
        process = None
        meter = Meter()

        def request(path, body=None, expected=200):
            conn = http.client.HTTPConnection('127.0.0.1', port, timeout=15)
            try:
                raw = body if isinstance(body, bytes) else json.dumps(body).encode() if body is not None else None
                conn.request('POST' if body is not None else 'GET', path, raw,
                             {'X-GW-Token':'conversation-fixture', 'X-GW-Setup':'1', 'Content-Type':'application/json'})
                response = conn.getresponse()
                data = json.loads(response.read())
                assert response.status == expected, (path, response.status, data)
                return data
            finally:
                conn.close()

        def action(action, expected=200, **fields):
            return request('/api/plugins', dict(action=action, **fields), expected)

        def start():
            nonlocal process
            process = subprocess.Popen([str(ROOT / 'tests/event_fixture'), str(port), str(peer), name],
                                       env=env, stdout=log, stderr=log)
            deadline = time.monotonic() + 15
            while True:
                try:
                    if request('/api/status')['conn']['state'] == 'ready':
                        return
                except (OSError, http.client.HTTPException):
                    pass
                assert process.poll() is None and time.monotonic() < deadline
                time.sleep(.025)

        def stop():
            if process is not None and process.poll() is None:
                process.send_signal(signal.SIGTERM)
                process.wait(timeout=15)
                assert process.returncode == 0

        def thread(task):
            tid = request('/api/threads', {'pluginTaskId':task['id']})['thread']['id']
            action('task.update', id=task['id'], threadId=tid)
            return tid

        def delete(tid):
            return request('/api/threads/' + tid + '/delete', {'confirm':True})

        try:
            start()
            payload = b'Fixture channel map'
            ref = request('/api/uploads', {'name':'channel-map.txt', 'size':len(payload), 'mime':'text/plain'})['id']
            request('/api/uploads/' + ref + '/0', payload)
            request('/api/uploads/' + ref + '/complete', {})
            task = action('task.create', requestId='conversation-delete', protocol='custom', goal='Keep this task',
                          answers={'port':'COM1'}, attachments=[ref])
            tid = thread(task)
            task = action('task.update', id=task['id'], phase='needs_input',
                          questions=[{'id':'address', 'title':'Which address?'}])
            original = {k:task[k] for k in ('id','goal','workspace','phase','answers','questions','references')}
            delete(tid)
            saved = action('task.get', id=task['id'])
            assert not saved.get('threadId') and saved['deletedThreadId'] == tid and saved['threadDeletedAt'] > 0
            assert {k:saved[k] for k in original} == original
            assert json.loads((Path(saved['workspace']) / 'task.json').read_text())['deletedThreadId'] == tid
            assert any(t['id'] == task['id'] for t in action('list')['tasks'])
            assert ref in {item['id'] for item in request('/api/library')['files']}
            action('task.update', id=task['id'], threadId=tid, expected=409)
            print('PASS deleting a conversation retains the task, workspace, goal, answers, questions and materials; old association is durably cleared', flush=True)

            replacement = thread(saved)
            assert replacement != tid
            rebound = action('task.get', id=task['id'])
            assert rebound['threadId'] == replacement and 'threadDeletedAt' not in rebound and 'deletedThreadId' not in rebound
            assert {k:rebound[k] for k in original} == original
            delete(tid)  # Duplicate/late deletion must not detach the replacement.
            time.sleep(.35)
            assert action('task.get', id=task['id'])['threadId'] == replacement
            frames = [json.loads(line) for line in (home / 'peer.rpc.jsonl').read_text().splitlines()]
            contexts = [f['params'] for f in frames if f['method'] == 'thread/start']
            assert len(contexts) == 2 and all(c['cwd'] == task['workspace'] for c in contexts)
            assert 'replacement conversation' in contexts[-1]['developerInstructions']
            assert not any(f['method'] == 'turn/start' for f in frames)
            print('PASS a replacement conversation reuses the saved task workspace and instructions; duplicate deletion leaves the new link intact', flush=True)

            request('/api/threads/not-created-by-fixture/delete', {'confirm':True}, expected=502)
            assert action('task.get', id=task['id'])['threadId'] == replacement
            print('PASS a refused delete leaves the task association intact', flush=True)

            abandoned = action('task.create', requestId='abandoned-delete', protocol='custom', goal='Keep after tab disconnects')
            abandoned_tid = thread(abandoned)
            conn = http.client.HTTPConnection('127.0.0.1', port, timeout=3)
            conn.request('POST', '/api/threads/' + abandoned_tid + '/delete', json.dumps({'confirm':True}),
                         {'X-GW-Token':'conversation-fixture','X-GW-Setup':'1','Content-Type':'application/json'})
            deadline = time.monotonic() + .2
            while True:
                frames = [json.loads(line) for line in (home / 'peer.rpc.jsonl').read_text().splitlines()]
                if any(f['method']=='thread/delete' and f['params']['threadId']==abandoned_tid for f in frames):
                    break
                assert time.monotonic() < deadline
                time.sleep(.005)
            conn.close()  # Drop the HTTP reply; the connector notification must finish detaching.
            deadline = time.monotonic() + 3
            while action('task.get', id=abandoned['id']).get('threadId'):
                assert time.monotonic() < deadline
                time.sleep(.02)
            assert action('task.get', id=abandoned['id'])['deletedThreadId'] == abandoned_tid
            print('PASS connector deletion notifications detach the task even when the deleting browser disconnects before the HTTP reply', flush=True)

            running = action('task.create', requestId='running-conversation', protocol='modbus-tcp',
                             goal='Collect every 0.1 seconds', answers={'address':'127.0.0.1:' + str(meter.port)})
            running = action('native.prepare', taskId=running['id'], definition={'points':[
                {'key':'temperature','name':'Temperature','function':3,'address':0,'type':'float32','byteOrder':'ABCD'}]})
            running = action('task.activate', id=running['id'], revision=running['setup']['revision'],
                             config=running['setup']['config'], start=True)
            active_tid = thread(running)
            before = action('list')
            deadline = time.monotonic() + 5
            while meter.reads < 2:
                assert time.monotonic() < deadline
                time.sleep(.02)
            reads = meter.reads
            delete(active_tid)
            detached = action('task.get', id=running['id'])
            assert detached['phase'] == 'installed' and detached['setup']['enabled']
            after = action('list')
            assert after['plugins'] == before['plugins'] and after['instances'] == before['instances']
            deadline = time.monotonic() + 5
            while meter.reads <= reads:
                assert time.monotonic() < deadline
                time.sleep(.02)
            active_replacement = thread(detached)
            assert action('task.get', id=running['id'])['phase'] == 'installed'
            print('PASS deleting and replacing an installed plugin conversation preserves plugin/config/instance and real loopback acquisition continues', flush=True)

            delete(replacement)
            expected = action('task.get', id=task['id'])
            stop()
            start()
            restored = action('task.get', id=task['id'])
            assert restored['threadDeletedAt'] == expected['threadDeletedAt'] and not restored.get('threadId')
            assert {k:restored[k] for k in original} == original
            assert action('task.get', id=running['id'])['threadId'] == active_replacement
            action('instance.stop', id=running['setup']['instanceId'])
            print('PASS deletion metadata and replacement associations survive gateway restart without creating tasks or model turns', flush=True)
        except BaseException:
            log.flush();log.seek(0)
            print(log.read()[-6000:], flush=True)
            raise
        finally:
            stop()
            meter.close()
            log.close()


if __name__ == '__main__':
    main()
