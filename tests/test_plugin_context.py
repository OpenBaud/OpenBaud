"""Plugin submissions, history pagination and document lifecycle through real HTTP.

The connector supplies deterministic history; registry and upload storage are real
and confined to a temporary HOME. No model or industrial device is contacted.
"""
import http.client
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
TOKEN = 'plugin-context-fixture'


def main():
    with tempfile.TemporaryDirectory(prefix='plugin-context-', dir=ROOT / '.build') as temporary:
        home = Path(temporary)
        (home / '.codex').mkdir()
        history = home / 'history.json'
        history.write_text('{"data":[]}')
        with socket.socket() as sock:
            sock.bind(('127.0.0.1', 0))
            port = sock.getsockname()[1]
        env = dict(os.environ, HOME=str(home), CODEX_HOME=str(home / '.codex'),
                   GW_PLUGIN_USER_HOME=str(home), GW_PLUGIN_HOME=str(home / 'gateway'),
                   GW_UPLOAD_DIR=str(home / 'uploads'), GW_PLUGIN_SDK=str(ROOT / 'sdk'),
                   GW_TEST_HISTORY_PATH=str(history), GW_TOKEN=TOKEN)
        process = None

        def request(path, body=None, expected=200):
            conn = http.client.HTTPConnection('127.0.0.1', port, timeout=15)
            try:
                payload = body if isinstance(body, bytes) else json.dumps(body).encode() if body is not None else None
                conn.request('POST' if body is not None else 'GET', path, body=payload,
                             headers={'X-GW-Token': TOKEN, 'X-GW-Setup': '1', 'Content-Type': 'application/json'})
                response = conn.getresponse()
                data = json.loads(response.read())
                assert response.status == expected, (path, response.status, data)
                return data
            finally:
                conn.close()

        def action(name, **fields):
            return request('/api/plugins', dict(action=name, **fields))

        def start():
            nonlocal process
            process = subprocess.Popen([str(ROOT / 'tests/httpd_fixture'), str(port)], env=env,
                                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            for _ in range(120):
                try:
                    request('/api/plugins')
                    return
                except OSError:
                    time.sleep(.025)
            raise AssertionError('Context fixture did not start')

        def stop():
            nonlocal process
            if process is not None:
                process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)
                process = None

        def user(ident, text):
            return {'item': {'type': 'userMessage', 'id': ident, 'content': [{'type': 'text', 'text': text}]}}

        def page(rows, cursor=None):
            history.write_text(json.dumps(dict(data=rows, nextCursor=cursor)))

        try:
            start()
            content = b'Isolated protocol reference.'
            uploaded = request('/api/uploads', {'name': 'protocol-reference.docx', 'size': len(content), 'mime': 'application/octet-stream'})['id']
            request('/api/uploads/' + uploaded + '/0', content)
            request('/api/uploads/' + uploaded + '/complete', {})
            original = {'connection': 'serial', 'port': 'COM1', 'parameters': '9600 8 N 1'}
            task = action('task.create', requestId='context-serial', protocol='modbus-rtu',
                          goal='Read eight channels every ten seconds',
                          answers=dict(original, password='not-public-context', privateKey='not-public-context'),
                          attachments=[uploaded])
            ctx = task['messageContext']
            assert ctx['source'] == 'submission' and ctx['protocol'] == 'modbus-rtu' and ctx['answers'] == original
            assert ctx['attachments'][0]['id'] == uploaded and ctx['attachments'][0]['size'] == len(content)
            assert 'not-public-context' not in json.dumps(ctx) and 'path' not in ctx['attachments'][0]
            assert action('task.create', requestId='context-serial', goal='Retry')['submission'] == task['submission']
            changed = {'connection': 'serial', 'port': 'COM9', 'parameters': '19200 8 E 1'}
            action('task.update', id=task['id'], threadId='context-thread', answers=changed,
                   submission={'answers': {'port': 'forged'}})
            assert action('task.get', id=task['id'])['messageContext']['answers'] == original
            print('PASS creation context includes documents and whitelisted submitted fields; updates cannot rewrite it', flush=True)

            initial = user('initial', task['goal'])
            repeated = user('repeated', task['goal'])
            page([repeated, initial], 'older')
            assert all('pluginContext' not in item for item in request('/api/threads/context-thread/items')['items'])
            page([repeated, initial])
            items = request('/api/threads/context-thread/items?cursor=older')['items']
            assert 'pluginContext' not in items[0] and items[1]['pluginContext'] == ctx
            assert items[1]['input'] == [{'text': task['goal']}], 'Stored user text must stay verbatim'
            assert all('pluginContext' not in item for item in request('/api/threads/unrelated/items')['items'])
            page([repeated, user('different-initial', 'A different request')])
            assert all('pluginContext' not in item for item in request('/api/threads/context-thread/items')['items'])
            print('PASS paged history enriches only the matching initial goal and leaves unrelated messages untouched', flush=True)

            auto = action('task.create', requestId='context-auto', protocol='auto', goal='Identify the protocol',
                          answers={'connection': 'network', 'address': '192.0.2.10:502'})
            action('task.update', id=auto['id'], protocol='modbus-tcp', threadId='auto-context-thread',
                   answers={'connection': 'network', 'address': '192.0.2.20:502'})
            stop()
            start()
            page([user('auto-first', auto['goal'])])
            stored = request('/api/threads/auto-context-thread/items')['items'][0]['pluginContext']
            assert stored['protocol'] == 'auto' and stored['answers']['address'] == '192.0.2.10:502'
            assert stored['source'] == 'submission'
            print('PASS initial protocol and address survive confirmation, later edits and a process restart', flush=True)

            stop()
            state_path = home / 'gateway/state.json'
            state = json.loads(state_path.read_text())
            assert not state['tasks']
            import hashlib
            sidecar=home/'gateway/conversation-cards/plugin-setup'/(hashlib.sha256(b'context-thread').hexdigest()+'.json')
            sidecar.unlink()
            legacy=dict(task,answers=changed,threadId='context-thread')
            state['schema']=1;state['tasks']=[legacy]
            legacy.pop('submission')
            state_path.write_text(json.dumps(state))
            Path(task['workspace'], 'task.json').write_text(json.dumps(legacy))
            start()
            page([initial])
            fallback = request('/api/threads/context-thread/items')['items'][0]['pluginContext']
            assert fallback['source'] == 'task' and fallback['answers'] == changed
            assert fallback['attachments'][0]['id'] == uploaded
            assert 'submission' not in action('task.get', id=task['id']), 'History reads must not migrate or rewrite legacy tasks'
            print('PASS existing conversations recover retained task information without rewriting history or legacy state', flush=True)

            action('task.update', id=task['id'], phase='failed')
            request('/api/library', {'action': 'delete', 'id': uploaded, 'confirm': True}, expected=409)
            assert request('/api/library',{'action':'detail','id':uploaded})['protected']
            print('PASS historical references belong to the conversation after migration', flush=True)
            stop()
            start();stop();start()
            page([initial])
            restored=request('/api/threads/context-thread/items')
            assert restored['pluginTask']['goal']==task['goal']
            assert restored['items'][0]['pluginContext']['answers']==changed
            assert not json.loads(state_path.read_text())['tasks']
            assert not Path(task['workspace'],'task.json').exists()
            print('PASS the transcript restores the original goal and confirmation after migration and a cold restart', flush=True)
        finally:
            stop()


if __name__ == '__main__':
    main()
