"""Opt-in installed Codex compatibility test. Uses ONLY a temporary CODEX_HOME,
synthetic conversations and a loopback Responses stub; no real provider calls.
Run: make tests/event_fixture && python3 tests/test_codex_resume.py /path/to/codex
"""
import gzip
import http.client
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
requests = []


class Provider(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        assert self.path == '/v1/responses', self.path
        raw = self.rfile.read(int(self.headers['Content-Length']))
        if self.headers.get('Content-Encoding') == 'gzip': raw = gzip.decompress(raw)
        body = json.loads(raw)
        requests.append(body)
        n = len(requests)
        answer = 'fixture answer %d' % n
        item = {'id':'msg_%d'%n, 'type':'message', 'role':'assistant', 'status':'completed',
                'content':[{'type':'output_text', 'text':answer, 'annotations':[]}]}
        result = {'id':'resp_%d'%n, 'object':'response', 'created_at':int(time.time()), 'status':'completed',
                  'output':[item], 'usage':{'input_tokens':20, 'output_tokens':5, 'total_tokens':25}}
        events = [
            {'type':'response.created', 'response':dict(result, status='in_progress', output=[])},
            {'type':'response.output_item.added', 'output_index':0, 'item':dict(item, status='in_progress', content=[])},
            {'type':'response.content_part.added', 'item_id':item['id'], 'output_index':0, 'content_index':0,
             'part':{'type':'output_text', 'text':'', 'annotations':[]}},
            {'type':'response.output_text.delta', 'item_id':item['id'], 'output_index':0, 'content_index':0, 'delta':answer},
            {'type':'response.output_text.done', 'item_id':item['id'], 'output_index':0, 'content_index':0, 'text':answer},
            {'type':'response.output_item.done', 'output_index':0, 'item':item},
            {'type':'response.completed', 'response':result},
        ]
        payload = ''.join('event: '+e['type']+'\ndata: '+json.dumps(e)+'\n\n' for e in events).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.send_header('Content-Length', str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)


class Gateway:
    def __init__(self, codex, work, env):
        with socket.socket() as s:
            s.bind(('127.0.0.1', 0)); self.port = s.getsockname()[1]
        self.log = (work/'gateway.log').open('a+')
        self.proc = subprocess.Popen([str(ROOT/'tests/event_fixture'), str(self.port), codex, str(work)],
                                     env=env, stdout=self.log, stderr=self.log)
        self.wait_ready()

    def call(self, path, body=None):
        conn = http.client.HTTPConnection('127.0.0.1', self.port, timeout=12)
        try:
            conn.request('GET' if body is None else 'POST', path, None if body is None else json.dumps(body),
                         {'Content-Type':'application/json', 'X-GW-Setup':'1'})
            r = conn.getresponse(); data = json.loads(r.read())
            assert r.status == 200, (r.status, data)
            return data
        finally: conn.close()

    def wait_ready(self):
        end = time.monotonic() + 20
        while time.monotonic() < end:
            try:
                if self.call('/api/status')['conn']['state'] == 'ready': return
            except OSError: pass
            assert self.proc.poll() is None, 'gateway exited'
            time.sleep(.05)
        self.log.seek(0)
        raise AssertionError('gateway not ready: '+self.log.read())

    def turn(self, tid, message, answer):
        result = self.call('/api/threads/'+tid+'/turns', {'text':message})
        assert result['ok'] is True
        self.wait_ready()
        history = self.call('/api/threads/'+tid+'/items')
        assert answer in json.dumps(history), history
        return history

    def close(self):
        self.proc.send_signal(signal.SIGTERM)
        self.proc.wait(timeout=10)
        assert self.proc.returncode == 0
        self.log.close()


def test_managed_provider_restart(codex, provider):
    with tempfile.TemporaryDirectory(prefix='gw-managed-resume-') as name:
        base = Path(name); home = base/'codex'; work = base/'work'; home.mkdir(); work.mkdir()
        settings = base/'settings.json'
        settings.write_text(json.dumps(dict(model='fixture-model', baseUrl='http://127.0.0.1:%d/v1' % provider.server_port,
                                           apiKey='fixture-key', revision=1)))
        permissions = base/'permissions.json'
        permissions.write_text(json.dumps(dict(sandbox='workspace-write', approvalPolicy='never',
                                                networkAccess=False, revision=1)))
        identity = base/'settings.json.provider'
        legacy_id = 'de' * 16
        identity.write_text(legacy_id)
        env = {'PATH':'/usr/local/bin:/usr/bin:/bin', 'HOME':str(base), 'CODEX_HOME':str(home),
               'LANG':'C.UTF-8', 'NO_PROXY':'127.0.0.1,localhost', 'OTEL_SDK_DISABLED':'true',
               'GW_SETTINGS_PATH':str(settings), 'GW_PERMISSIONS_PATH':str(permissions),
               'GW_HISTORY_HOME':str(base/'history'), 'GW_DISABLE_LANBRIDGE':'1'}
        first = len(requests)
        gateway = Gateway(codex, work, env)
        try:
            thread = gateway.call('/api/threads', {})['thread']
            assert thread['modelProvider']=='gateway_managed_'+legacy_id, thread['modelProvider']
            tid = thread['id']
            gateway.turn(tid, 'synthetic legacy provider question', 'fixture answer %d' % (first+1))
        finally: gateway.close()
        identity.unlink()  # Simulate a chat whose old boot-specific provider is absent at startup.
        gateway = Gateway(codex, work, env)
        try:
            stable_id = identity.read_text()
            assert len(stable_id)==32 and stable_id!=legacy_id and identity.stat().st_mode & 0o777 == 0o600
            gateway.turn(tid, 'synthetic legacy provider continuation', 'fixture answer %d' % (first+2))
            fresh = gateway.call('/api/threads', {})['thread']
            assert fresh['modelProvider']=='gateway_managed_'+stable_id
            gateway.turn(fresh['id'], 'synthetic stable provider question', 'fixture answer %d' % (first+3))
        finally: gateway.close()
        gateway = Gateway(codex, work, env)
        try:
            assert identity.read_text()==stable_id
            gateway.turn(fresh['id'], 'synthetic stable provider continuation', 'fixture answer %d' % (first+4))
        finally: gateway.close()
        assert len(requests)==first+4, 'Recovery must start each model turn exactly once'
        legacy_turn = json.dumps(requests[first+1]['input'])
        assert legacy_turn.count('synthetic legacy provider question')==1
        assert legacy_turn.count('synthetic legacy provider continuation')==1
        print('PASS legacy managed provider alias restores the same chat; stable provider survives subsequent gateway restart', flush=True)


def main():
    codex = str(Path(sys.argv[1]).resolve())
    version = subprocess.check_output([codex,'--version'], text=True).strip()
    provider = ThreadingHTTPServer(('127.0.0.1',0), Provider)
    threading.Thread(target=provider.serve_forever, daemon=True).start()
    try:
        with tempfile.TemporaryDirectory(prefix='gw-real-resume-') as name:
            base = Path(name); home = base/'codex'; work = base/'work'; home.mkdir(); work.mkdir()
            (home/'config.toml').write_text(
                'model = "fixture-model"\nmodel_provider = "fixture"\nmodel_supports_reasoning_summaries = true\napproval_policy = "never"\nsandbox_mode = "read-only"\n'
                '[model_providers.fixture]\nname = "Local test only"\nwire_api = "responses"\nrequires_openai_auth = false\n'
                'supports_websockets = false\nbase_url = "http://127.0.0.1:%d/v1"\n' % provider.server_port)
            env = {'PATH':'/usr/local/bin:/usr/bin:/bin', 'HOME':str(base), 'CODEX_HOME':str(home),
                   'LANG':'C.UTF-8', 'NO_PROXY':'127.0.0.1,localhost', 'OTEL_SDK_DISABLED':'true'}
            gateway = Gateway(codex, work, env)
            try:
                tid = gateway.call('/api/threads', {})['thread']['id']
                gateway.turn(tid, 'synthetic first question 6b56b857', 'fixture answer 1')
            finally: gateway.close()
            # Upgrades must use max even when an older native config sets high.
            config = home/'config.toml'
            config.write_text('model_reasoning_effort = "high"\n' + config.read_text())
            gateway = Gateway(codex, work, env)
            try:
                assert tid in json.dumps(gateway.call('/api/threads'))
                assert 'fixture answer 1' in json.dumps(gateway.call('/api/threads/'+tid+'/items'))
                history = gateway.turn(tid, 'synthetic continuation 83a72a38', 'fixture answer 2')
                assert 'fixture answer 1' in json.dumps(history)
                new_tid = gateway.call('/api/threads', {})['thread']['id']
                assert new_tid != tid
                gateway.turn(new_tid, 'synthetic new thread after upgrade', 'fixture answer 3')
            finally: gateway.close()
            assert len(requests) == 3, 'A rejected start must not call the model or duplicate input'
            context = json.dumps(requests[1]['input'])
            assert context.count('synthetic first question 6b56b857') == 1
            assert context.count('fixture answer 1') == 1
            assert context.count('synthetic continuation 83a72a38') == 1
            for payload in requests:
                assert 'Make the final answer easy to scan' in json.dumps(payload), 'Application presentation context must reach the model'
                assert payload.get('reasoning', {}).get('effort') == 'max', payload.get('reasoning')
            assert 'Make the final answer easy to scan' not in json.dumps(history), 'Presentation context must not become a user message'
            print(json.dumps({'passed':True, 'codex':version, 'gateway_restarts':1, 'same_thread':True,
                              'prior_user_and_assistant_context':True, 'provider_requests':len(requests),
                              'reasoning_effort':'max', 'native_high_overridden':True,
                              'new_thread_after_upgrade':True,
                              'provider':'loopback stub', 'production_conversations_touched':False}))
        test_managed_provider_restart(codex, provider)
    finally:
        provider.shutdown(); provider.server_close()

if __name__ == "__main__":
    main()
