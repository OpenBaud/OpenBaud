"""End-to-end event-loop regression using the production C modules."""
import concurrent.futures
import contextlib
import http.client
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
FAKE = ROOT / 'tests/fake_codex.py'
FAKE.chmod(0o755)

class Server:
    def __init__(self, mode=''):
        self.tmp = tempfile.TemporaryDirectory(prefix='gw-event-test-')
        self.state = Path(self.tmp.name) / 'boots'
        with socket.socket() as s:
            s.bind(('127.0.0.1', 0))
            self.port = s.getsockname()[1]
        env = dict(os.environ, FAKE_MODE=mode, FAKE_STATE=str(self.state),
                   GW_UPLOAD_DIR=str(Path(self.tmp.name) / 'uploads'))
        self.log = open(Path(self.tmp.name) / 'log', 'w+')
        self.proc = subprocess.Popen([str(ROOT/'tests/event_fixture'), str(self.port), str(FAKE), self.tmp.name], env=env, stdout=self.log, stderr=self.log)
        try:
            self.wait_ready(15 if mode == 'handshake_hang' else 4)
        except BaseException:
            self.close()
            raise

    def request(self, path, body=None, timeout=13, headers=None):
        conn = http.client.HTTPConnection('127.0.0.1', self.port, timeout=timeout)
        try:
            payload = body if isinstance(body, bytes) else json.dumps(body).encode() if body is not None else None
            conn.request('POST' if body is not None else 'GET', path, payload, headers or {})
            response = conn.getresponse()
            raw = response.read()
            return response.status, json.loads(raw) if 'json' in response.getheader('Content-Type', '') else raw
        finally:
            conn.close()

    def wait_ready(self, timeout=5):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            try:
                code, data = self.request('/api/status', timeout=.5)
                if code == 200 and data['conn']['state'] == 'ready':
                    return
            except (OSError, http.client.HTTPException):
                pass
            if self.proc.poll() is not None:
                break
            time.sleep(.025)
        self.log.seek(0)
        raise AssertionError('server not ready: ' + self.log.read())

    def close(self):
        child_path = Path(str(self.state)+'.pid')
        child = int(child_path.read_text()) if child_path.exists() else -1
        start = time.monotonic()
        self.proc.send_signal(signal.SIGTERM)
        while child > 0 and Path(f'/proc/{child}').exists() and time.monotonic() - start < 4:
            time.sleep(.01)
        child_elapsed = time.monotonic() - start
        try:
            # LeakSanitizer pauses the exited application's remaining thread in
            # ptrace_stop for its scan. Keep the child-reaping deadline separate.
            self.proc.wait(timeout=float(os.environ.get('GW_TEST_EXIT_TIMEOUT', '4')))
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
            raise
        assert self.proc.returncode == 0, self.proc.returncode
        assert not Path(f'/proc/{child}').exists(), f'unreaped child {child}'
        assert child_elapsed < 4, child_elapsed
        self.log.close()
        self.tmp.cleanup()
        return child_elapsed

@contextlib.contextmanager
def server(mode=''):
    s = Server(mode)
    try:
        yield s
    finally:
        s.close()

def event_stream(s):
    conn = http.client.HTTPConnection('127.0.0.1', s.port, timeout=4)
    conn.request('GET', '/api/events')
    response = conn.getresponse()
    assert response.status == 200
    return conn, response

def next_event(response):
    event, data = '', ''
    while True:
        line = response.readline().decode().rstrip('\r\n')
        if not line and event:
            return event, json.loads(data)
        if line.startswith('event: '): event = line[7:]
        if line.startswith('data: '): data = line[6:]

def until_event(response, wanted):
    for _ in range(20):
        name, data = next_event(response)
        if name == wanted: return data
    raise AssertionError('event missing: '+wanted)

with server('large_output') as s:
    child = Path(str(s.state)+'.pid').read_text()
    conn, stream = event_stream(s)
    assert s.request('/api/threads/fixture/turns', {'text':'read-only output'})[0] == 200
    omitted = until_event(stream, 'cmd_output_omitted')
    assert omitted['itemId'] == 'read' and omitted['turnId'] == 'big-turn'
    item = until_event(stream, 'item_completed')['item']
    assert item['outputTruncated'] and item['status'] == 'completed' and 'aggregatedOutput' not in item
    assert until_event(stream, 'turn_completed')['status'] == 'completed'
    assert s.request('/api/status')[1]['conn']['state'] == 'ready'
    assert s.request('/api/threads')[0] == 200
    assert Path(str(s.state)+'.pid').read_text() == child and s.state.read_text().strip() == '1'
    assert Path(str(s.state)+'.starts').read_text().splitlines() == ['start']
    assert s.request('/api/threads/fixture/turns', {'text':'unknown result'})[0] == 200
    assert until_event(stream, 'turn_status_uncertain')['turnId'] == 'big-turn'
    assert '未确认' in until_event(stream, 'turn_error')['message']
    assert s.request('/api/status')[1]['conn']['state'] == 'ready'
    assert Path(str(s.state)+'.pid').read_text() == child
    assert Path(str(s.state)+'.starts').read_text().splitlines() == ['start','start']
    conn.close()
    print('PASS multi-megabyte command records retain turn completion, the original child and exactly one turn/start',flush=True)

with server('pagination') as s, concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
    from urllib.parse import quote
    code, first = s.request('/api/threads')
    assert code == 200 and first['nextCursor'] == 'page:+/2'
    code, second = s.request('/api/threads?cursor='+quote(first['nextCursor'],safe='')+'&search='+quote('旧会话',safe=''))
    assert code == 200 and second['nextCursor'] is None and second['threads'][0]['title'] == '旧会话'
    code, items = s.request('/api/threads/fixture/items')
    assert code == 200 and items['order'] == 'desc' and items['items'][0]['text'] == '60' and len(items['items']) == 30
    code, older = s.request('/api/threads/fixture/items?cursor='+quote(items['nextCursor'],safe=''))
    assert code == 200 and older['nextCursor'] is None and older['items'][-1]['text'] == '1'
    for query in ('cursor=%00','cursor=%GG','cursor=a&cursor=b','cursor='+'a'*513,'search='+'a'*241):
        assert s.request('/api/threads?'+query)[0] == 400, query[:30]
    assert s.request('/api/threads/fixture/delete', {'confirm':True})[0] == 403
    headers={'X-GW-Setup':'1'}
    assert s.request('/api/threads/fixture/delete', {}, headers=headers)[0] == 400
    conn, stream = event_stream(s)
    pending = pool.submit(s.request, '/api/threads/fixture/delete', {'confirm':True}, 13, headers)
    time.sleep(.08)
    assert s.request('/api/threads/fixture/turns', {'text':'do not execute'})[0] == 409
    assert pending.result()[0] == 200
    assert until_event(stream,'thread_deleted')['threadId'] == 'fixture'
    stream.close(); conn.close()
    print('PASS bounded cursor/search passthrough, history direction, guarded deletion and cross-tab event', flush=True)

with server() as s, concurrent.futures.ThreadPoolExecutor(max_workers=12) as pool:
    deadline = time.monotonic() + 2
    while True:
        code, sampled = s.request('/api/status')
        if code == 200 and not sampled['sampling']:
            break
        assert time.monotonic() < deadline
        time.sleep(.02)
    assert abs(time.time() - sampled['sampledAt']) < 10
    assert isinstance(sampled['net'].get('mem'), dict)
    print('PASS status exposes cached telemetry timestamp and memory snapshot', flush=True)
    slow = pool.submit(s.request, '/api/threads/slow/items')
    time.sleep(.1)
    start = time.monotonic()
    assert s.request('/api/status')[0] == 200
    assert s.request('/')[0] == 200
    assert s.request('/api/threads/fast/items')[1]['items'][0]['text'] == 'fast'
    elapsed = time.monotonic() - start
    assert elapsed < .5, elapsed
    assert not slow.done()
    assert slow.result()[1]['items'][0]['text'] == 'slow'
    print(f'PASS delayed RPC leaves status/static/other RPC responsive ({elapsed*1000:.1f} ms)', flush=True)

    # Disconnect/reuse slots while old response is in flight.
    sock = socket.create_connection(('127.0.0.1', s.port))
    sock.sendall(b'GET /api/threads/slow/items HTTP/1.1\r\nHost: localhost\r\n\r\n')
    time.sleep(.08)
    sock.close()
    results = list(pool.map(lambda _: s.request('/api/threads/fast/items'), range(12)))
    assert all(r[1]['items'][0]['text'] == 'fast' for r in results)
    time.sleep(1.6)
    assert s.request('/api/threads/fast/items')[1]['items'][0]['text'] == 'fast'
    print('PASS disconnected-client completion cannot reach a reused client slot', flush=True)

    # Large frame and slow reader exercise queued HTTP output.
    conn = http.client.HTTPConnection('127.0.0.1', s.port, timeout=5)
    conn.connect()
    conn.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8192)
    conn.request('GET', '/api/threads/large/items')
    response = conn.getresponse()
    time.sleep(.2)
    raw = response.read()
    assert response.status == 200 and len(json.loads(raw)['items'][0]['text']) == 900006
    conn.close()
    print('PASS 900 KB RPC frame and complete response to a slow reader', flush=True)

    # One absent response must expire independently while other clients progress.
    start = time.monotonic()
    never = pool.submit(s.request, '/api/threads/never/items')
    time.sleep(.1)
    assert s.request('/api/threads')[0] == 200
    assert never.result()[0] == 504
    assert 9.5 < time.monotonic() - start < 11.5
    assert s.request('/api/status')[1]['conn']['state'] == 'ready'
    print('PASS per-request timer returns 504 without blocking the HTTP loop', flush=True)

    assert s.request('/api/threads/fixture/turns', {'text':'fail'})[0] == 502
    assert s.request('/api/status')[1]['conn']['state'] == 'ready'
    failed_conn, failed_stream = event_stream(s)
    code, acknowledgement = s.request('/api/threads/fixture/turns', {'text':'completion-failure'})
    assert code == 200 and acknowledgement['turn']['id'] == 'turn-failed'
    started = until_event(failed_stream, 'turn_started')
    assert started['turnId'] == 'turn-failed'
    failure = until_event(failed_stream, 'turn_completed')
    assert failure['turnId'] == 'turn-failed'
    assert failure['status'] == 'failed' and '模型连接失败或超时' in failure['message']
    assert 'private-fixture-value' not in json.dumps(failure)
    failed_stream.close(); failed_conn.close()
    code, acknowledgement = s.request('/api/threads/fixture/turns', {'text':'delay 2 turn-interrupt'})
    assert code == 200 and acknowledgement['turn']['id'] == 'turn-interrupt'
    assert s.request('/api/threads/fixture/interrupt', {'turnId':'obsolete'})[0] == 200
    time.sleep(.05)
    assert s.request('/api/status')[1]['conn']['turnId'] == 'turn-interrupt'
    assert s.request('/api/threads/fixture/interrupt', {'turnId':'turn-interrupt'})[0] == 200
    s.wait_ready()
    print('PASS turn identity and failure propagate through HTTP and SSE; stale interrupt leaves the new turn running', flush=True)
    assert s.request('/api/threads/fixture/turns', {'text':'approval-reconnect'})[0] == 200
    assert s.request('/api/status')[1]['conn']['threadId'] == 'fixture'
    first_conn, first = event_stream(s)
    snapshot = until_event(first, 'conn_state')
    assert snapshot['threadId'] == 'fixture' and snapshot['turnId'] == 'turn-fixture'
    approval = until_event(first, 'approval_request')
    assert approval['id'] == 700 and len(approval['approvalKey']) == 32
    time.sleep(1.1)
    second_conn, second = event_stream(s)
    assert until_event(second, 'conn_state')['threadId'] == 'fixture'
    replay = until_event(second, 'approval_request')
    assert replay['id'] == 700 and 0 < replay['ttlSec'] <= 59, replay
    assert replay['approvalKey'] == approval['approvalKey']
    assert s.request('/api/approvals/700', {'decision':'accept','approvalKey':replay['approvalKey']})[0] == 200
    closed = until_event(first, 'approval_closed')
    assert closed['decision'] == 'accept' and closed['by'] == 'web'
    s.wait_ready()
    first.close(); first_conn.close(); second.close(); second_conn.close()
    third_conn, third = event_stream(s)
    while True:
        event, payload = next_event(third)
        assert event != 'approval_request', 'Resolved approval replayed'
        if event == 'telemetry': break
    third.close(); third_conn.close()
    print('PASS reconnect restores running thread and pending approvals with remaining TTL and confirmed decision', flush=True)
    # Child exit is signalfd driven; recovery follows a one-shot retry timer.
    child = int(Path(str(s.state)+'.pid').read_text())
    os.kill(child, signal.SIGKILL)
    time.sleep(.15)
    assert s.request('/api/status')[1]['conn']['state'] == 'dead'
    s.wait_ready()
    assert int(s.state.read_text()) >= 2
    assert not Path(f'/proc/{child}').exists()
    print('PASS SIGCHLD reaping and timed reconnect', flush=True)

    # A never-acknowledged mutating request must not hold the state forever.
    code, upload = s.request('/api/uploads', {'name':'uncertain.txt','size':3,'mime':'text/plain'})
    assert code == 200
    asset = '/api/uploads/' + upload['id']
    assert s.request(asset + '/0', b'abc')[0] == 200
    assert s.request(asset + '/complete', {})[0] == 200
    assert s.request('/api/threads/fixture/turns', {'text':'hang','attachments':[upload['id']]})[0] == 504
    s.wait_ready()
    assert s.request(asset + '/delete', {})[0] == 409
    print('PASS unknown turn/start outcome resets connection and retains attachment references', flush=True)

    # Idle threads remain asleep, apart from real timer events.
    def ticks():
        stat = Path(f'/proc/{s.proc.pid}/stat').read_text().split()
        return int(stat[13]) + int(stat[14])
    before = ticks()
    time.sleep(1.2)
    assert ticks() - before <= 3
    print('PASS idle process does not spin', flush=True)

with server('resume') as s, concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
    conn, stream = event_stream(s)
    assert s.request('/api/threads/fixture/items')[0] == 200
    pending = pool.submit(s.request, '/api/threads/fixture/turns', {'text':'continue saved conversation'})
    time.sleep(.1)
    start = time.monotonic()
    assert s.request('/api/status')[1]['conn']['state'] == 'turn_running'
    assert s.request('/')[0] == 200 and time.monotonic() - start < .5
    assert s.request('/api/threads/fixture/turns', {'text':'concurrent'})[0] == 409
    assert pending.result()[0] == 200
    observed = []
    while 'turn_completed' not in observed:
        event, data = next_event(stream)
        observed.append(event)
        assert event != 'turn_error'
    assert observed.count('turn_started') == 1
    stream.close(); conn.close(); s.wait_ready()
    assert s.request('/api/threads/fixture/turns', {'text':'already loaded'})[0] == 200
    s.wait_ready()
    child = int(Path(str(s.state)+'.pid').read_text())
    os.kill(child, signal.SIGKILL)
    deadline = time.monotonic() + 5
    while int(s.state.read_text()) < 2:
        assert time.monotonic() < deadline
        time.sleep(.025)
    s.wait_ready()
    assert s.request('/api/threads/fixture/turns', {'text':'continue after child restart'})[0] == 200
    s.wait_ready()
    requests = [json.loads(line) for line in Path(str(s.state)+'.rpc.jsonl').read_text().splitlines()]
    assert [r['method'] for r in requests] == ['turn/start','thread/resume','turn/start','turn/start','turn/start','thread/resume','turn/start']
    assert requests[0]['params'] == requests[2]['params'] and requests[4]['params'] == requests[6]['params']
    print('PASS history resumes once after restart, no intermediate SSE error, warm turns avoid extra RPC, HTTP remains responsive', flush=True)

with server('resume_hang') as s:
    start = time.monotonic()
    assert s.request('/api/threads/fixture/turns', {'text':'do not retry timeout'})[0] == 504
    assert 9.5 < time.monotonic() - start < 11.5
    s.wait_ready()
    requests = [json.loads(line) for line in Path(str(s.state)+'.rpc.jsonl').read_text().splitlines()]
    assert [r['method'] for r in requests] == ['turn/start','thread/resume']
    print('PASS resume uses the original deadline and never sends a turn after timeout', flush=True)

with server('handshake_hang') as s:
    assert int(s.state.read_text()) >= 2
    print('PASS initialize deadline recovers a stuck handshake', flush=True)

with server('pipe_stall') as s, concurrent.futures.ThreadPoolExecutor() as pool:
    start = time.monotonic()
    stalled = pool.submit(s.request, '/api/threads/fixture/turns', {'text':'x'*16000})
    time.sleep(.1)
    assert s.request('/api/status')[0] == 200
    assert stalled.result()[0] == 503
    assert time.monotonic() - start < 7
    print('PASS non-reading child cannot block HTTP or pipe-write deadline', flush=True)

s = Server('stubborn')
elapsed = s.close()
assert 1.8 < elapsed < 3.5, elapsed
print(f'PASS shutdown escalates and reaps a SIGTERM-ignoring child ({elapsed:.2f}s)', flush=True)
