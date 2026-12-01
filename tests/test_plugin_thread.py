"""Creation -> task context -> real connector -> JSON-RPC child, no device I/O.

The normal peer is deterministic. An optional installed Codex path verifies only
thread creation in an isolated HOME with no turn/model request.
"""
import http.client
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
TOKEN = 'plugin-thread-regression'
GOAL = 'Read eight channels every 10 seconds'


def run(codex=None):
    with tempfile.TemporaryDirectory(prefix='plugin-thread-', dir=ROOT / '.build') as name:
        home = Path(name)
        (home / '.codex').mkdir()
        (home / '.codex/config.toml').write_text(
            'model = "fixture-model"\nmodel_provider = "fixture"\napproval_policy = "never"\nsandbox_mode = "read-only"\n'
            '[model_providers.fixture]\nname = "No model calls"\nwire_api = "responses"\n'
            'requires_openai_auth = false\nbase_url = "http://127.0.0.1:1/v1"\n')
        peer = Path(codex).resolve() if codex else ROOT / 'tests/fake_codex.py'
        if not codex:
            peer.chmod(0o755)
        state = home / 'peer-state'
        with socket.socket() as sock:
            sock.bind(('127.0.0.1', 0))
            port = sock.getsockname()[1]
        env = dict(os.environ, HOME=str(home), CODEX_HOME=str(home / '.codex'),
                   GW_PLUGIN_USER_HOME=str(home), GW_PLUGIN_HOME=str(home / 'plugins'),
                   GW_UPLOAD_DIR=str(home / 'uploads'), GW_PLUGIN_SDK=str(ROOT / 'sdk'),
                   GW_PERMISSIONS_PATH=str(home / 'permissions.json'),
                   GW_TOKEN=TOKEN, FAKE_MODE='plugin_context', FAKE_STATE=str(state))
        log = (home / 'gateway.log').open('w+')
        process = subprocess.Popen([str(ROOT / 'tests/event_fixture'), str(port), str(peer), str(home)],
                                   env=env, stdout=log, stderr=log)

        def request(path, body=None):
            conn = http.client.HTTPConnection('127.0.0.1', port, timeout=15)
            try:
                payload = body if isinstance(body, bytes) else json.dumps(body).encode() if body is not None else None
                conn.request('POST' if body is not None else 'GET', path, body=payload,
                             headers={'X-GW-Token': TOKEN, 'X-GW-Setup': '1', 'Content-Type': 'application/json'})
                response = conn.getresponse()
                data = json.loads(response.read())
                assert response.status == 200, (path, response.status, data)
                return data
            finally:
                conn.close()

        def action(action, **fields):
            return request('/api/plugins', dict(action=action, **fields))

        try:
            deadline = time.monotonic() + 20
            while True:
                try:
                    if request('/api/status')['conn']['state'] == 'ready':
                        break
                except OSError:
                    pass
                assert process.poll() is None and time.monotonic() < deadline, 'Connector did not become ready'
                time.sleep(.025)
            payload = b'Isolated channel reference, no hardware operation.'
            ref = request('/api/uploads', {'name':'channel-map.txt', 'size':len(payload), 'mime':'text/plain'})['id']
            request('/api/uploads/' + ref + '/0', payload)
            request('/api/uploads/' + ref + '/complete', {})
            serial_answers = {'connection':'serial', 'port':'COM1', 'parameters':'9600 8 N 1'}
            protocols = ['modbus-rtu'] if codex else ['auto', 'custom'] + [p['id'] for p in request('/api/plugins')['protocols']]
            for index, protocol in enumerate(protocols):
                answers = serial_answers
                if protocol == 'siemens-s7':
                    answers = {'connection':'network', 'address':'192.0.2.10:102', 'plcModel':'S7-200 SMART'}
                elif protocol == 'melsec-mc':
                    answers = {'connection':'network', 'address':'192.0.2.10:5000', 'plcModel':'MELSEC iQ-F (FX5)'}
                task = action('task.create', requestId='thread-' + str(index), protocol=protocol,
                              goal=GOAL, answers=answers, attachments=[ref])
                task_file = Path(task['workspace']) / 'task.json'
                before = task_file.read_bytes()
                assert json.loads(before)['answers'] == answers
                thread = request('/api/threads', {'pluginTaskId':task['id']})['thread']['id']
                assert thread and task_file.read_bytes() == before, 'Thread opening must not rewrite the saved task'
                saved = action('task.get', id=task['id'])
                assert saved['goal'] == GOAL and saved['answers'] == answers and not saved.get('threadId')
                assert saved['messageContext']['answers'] == answers
                assert saved['references'][0]['fileId'] == ref
                if not codex:
                    frames = [json.loads(line) for line in Path(str(state) + '.rpc.jsonl').read_text().splitlines()]
                    starts = [frame['params'] for frame in frames if frame['method'] == 'thread/start']
                    params = starts[-1]
                    context = params['developerInstructions']
                    assert len(context.encode()) > 2048, 'Regression must cross the former mailbox limit'
                    assert task['id'] in context and params['cwd'] == task['workspace']
                    assert context.endswith("Do not perform actuator writes or scan unrelated devices without the user's request.")
                    assert 'configuration confirmation card' in context and 'do not ask users to complete a blank plugin form' in context
                    assert len(context.encode())<=4096 and 'action=variables,instanceId' in context
                    assert 'Broker config may include accounts without passwords' in context and 'Keep mappings read-only by default' in context
                    assert 'Only explicit device-control requests' in context and 'source point also' in context and 'declares writable:true' in context
                    assert 'Never enable write access on existing collection points merely to create a service' in context
                    assert len(starts) == index + 1
            if not codex:
                action('task.update', id=task['id'], threadId=thread, phase='working')
                request('/api/threads/' + thread + '/turns', {'text':GOAL})
                frames = [json.loads(line) for line in Path(str(state) + '.rpc.jsonl').read_text().splitlines()]
                turns = [frame['params'] for frame in frames if frame['method'] == 'turn/start']
                assert len(turns) == 1 and turns[0]['input'][0]['text'] == GOAL and turns[0]['threadId'] == thread
                print('PASS all 12 protocol choices create task conversations through the real HTTP, storage and connector with complete >2048-byte instructions', flush=True)
                print('PASS original goal, connection answers including Siemens S7 and MELSEC MC PLC models, and document retained; opening is read-only and the bound conversation accepts one initial goal', flush=True)
            else:
                print('PASS installed Codex accepts the full generated plugin context in isolated thread/start, with no model turn or production task', flush=True)
        finally:
            process.send_signal(signal.SIGTERM)
            try:
                process.wait(timeout=12)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait(timeout=5)
            log.close()
            assert process.returncode == 0


if __name__ == '__main__':
    run(sys.argv[1] if len(sys.argv) > 1 else None)
