"""Real HTTP/disk/Curl path against a loopback model, never a cloud service."""
from pathlib import Path
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import http.client, json, os, socket, subprocess, tempfile, threading, time

ROOT=Path(__file__).resolve().parents[1]
seen=[]
class Model(BaseHTTPRequestHandler):
    def log_message(self,*args): pass
    def do_POST(self):
        data=json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        seen.append((self.path,dict(self.headers),data))
        assert self.path=='/v1/responses'
        assert data['input']=='Reply with OK.' and data['store'] is False and data['stream'] is True
        assert self.headers.get('Accept')=='text/event-stream'
        assert 'tools' not in data and data['max_output_tokens']==64
        assert self.headers.get('Authorization')=='Bearer fixture-secret'
        mode=data['model'];status=200
        result={'status':'completed','output':[{'type':'message','content':[{'type':'output_text','text':'OK'}]}]}
        if mode=='slow':time.sleep(1.4)
        if mode=='auth':status=401;result={'error':'fixture-secret'}
        if mode=='quota':status=429;result={'error':'fixture-secret'}
        if mode=='missing':status=404;result={}
        if mode=='redirect':status=302
        if mode=='invalid':result={'status':'failed','error':{'message':'fixture-secret'}}
        if mode=='oversize':result={'data':'x'*150000}
        content='application/json'
        if status==200 and mode!='nonstream':
            content='text/event-stream'
            event={'type':'response.completed' if mode!='invalid' else 'response.failed','response':result}
            if mode=='truncated':
                raw=b'data: {"type":"response.output_text.delta","delta":"partial"}\n\n'
            else:
                # Multi-line SSE data and CRLF should be accepted.
                raw=('data: {"type": '+json.dumps(event['type'])+',\r\ndata: "response": '+
                     json.dumps(result)+'}\r\n\r\n').encode()
        else:
            raw=json.dumps(result).encode()
        self.send_response(status)
        if status==302:self.send_header('Location','http://127.0.0.1:1/forbidden')
        self.send_header('Content-Type',content);self.send_header('Content-Length',str(len(raw)));self.end_headers()
        try:self.wfile.write(raw)
        except (BrokenPipeError,ConnectionResetError):pass

server=ThreadingHTTPServer(('127.0.0.1',0),Model)
thread=threading.Thread(target=server.serve_forever,daemon=True);thread.start()
with tempfile.TemporaryDirectory(prefix='gw-model-probe-') as directory:
    temp=Path(directory)
    with socket.socket() as sock:sock.bind(('127.0.0.1',0));port=sock.getsockname()[1]
    env={k:v for k,v in os.environ.items() if k.lower() not in ('http_proxy','https_proxy','all_proxy','no_proxy')}
    env.update(CODEX_HOME=directory,GW_SETTINGS_PATH=str(temp/'settings.json'),GW_CODEX_BIN=str(temp/'missing-codex'),
        GW_UPLOAD_DIR=str(temp/'uploads'),GW_HISTORY_HOME='',GW_RNDIS_CONFIG=str(temp/'rndis.ini'),
        GW_NTP_CONFIG=str(temp/'ntp.conf'),GW_DBUS_ADDRESS='unix:path='+str(temp/'unused.sock'),
        GW_TOKEN='probe-token',GW_DISABLE_NETWORK_SETUP='1',GW_DISABLE_LANBRIDGE='1')
    log=(temp/'server.log').open('w+')
    proc=subprocess.Popen([str(ROOT/'tests/event_fixture'),str(port),str(temp/'missing-codex'),directory],env=env,stdout=log,stderr=log)
    def request(path='/api/settings',body=None,auth=True,setup=True):
        conn=http.client.HTTPConnection('127.0.0.1',port,timeout=3)
        headers={'Content-Type':'application/json'}
        if auth:headers['X-GW-Token']='probe-token'
        if setup:headers['X-GW-Setup']='1'
        try:
            conn.request('POST' if body is not None else 'GET',path,json.dumps(body) if body is not None else None,headers)
            res=conn.getresponse();return res.status,json.loads(res.read())
        finally:conn.close()
    def wait(fn,seconds=8):
        deadline=time.monotonic()+seconds
        while time.monotonic()<deadline:
            try:
                result=fn()
                if result:return result
            except (OSError,http.client.HTTPException):pass
            time.sleep(.04)
        raise AssertionError('Condition timed out')
    def save(mode):
        old=request()[1]['model']
        code,result=request('/api/settings/model',{'revision':old['revision'],'model':mode,
            'baseUrl':'http://127.0.0.1:%d/v1/'%server.server_port,'apiKey':'fixture-secret','keyless':False})
        assert code==200,(code,result)
        return result['revision']
    def start(revision,proxy_revision=None):
        body={'revision':revision}
        if proxy_revision is not None:body['proxyRevision']=proxy_revision
        return request('/api/settings/model/test',body)
    def finished():return wait(lambda:(s:=request()[1]['modelTest']) and not s['busy'] and s['checkedAt'] and s)
    try:
        wait(lambda:request('/api/status')[0]==200)
        assert request('/api/settings/model/test',{'revision':0},auth=False)[0]==401
        assert request('/api/settings/model/test',{'revision':0},setup=False)[0]==403
        assert start(0)[0]==409
        revision=save('slow');assert start(revision-1)[0]==409
        began=time.monotonic();code,result=start(revision)
        assert code==200 and result['busy'] and time.monotonic()-began<.5
        assert start(revision)[0]==409
        for _ in range(8):
            began=time.monotonic();assert request('/api/status')[0]==200;assert time.monotonic()-began<.5
        result=finished();assert result['status']=='ok' and result['elapsedMs']>=1000 and not result['stale']
        assert len(seen)==1
        print('PASS asynchronous bounded model test, saved credentials, duplicate rejection, auth and responsive status',flush=True)
        for mode,expected in [('auth','鉴权'),('quota','限流'),('missing','不存在'),('redirect','重定向'),('invalid','完整'),('nonstream','流式'),('truncated','完整'),('oversize','过大')]:
            revision=save(mode);assert request()[1]['modelTest']['stale']
            assert start(revision)[0]==200
            result=finished();assert result['status']=='failed' and expected in result['message'],(mode,result)
            assert 'fixture-secret' not in json.dumps(request()[1])
        print('PASS categorized failures, redirects refused, oversized/invalid responses rejected, secrets never echoed',flush=True)
        revision=save('slow');assert start(revision)[0]==200
        wait(lambda:seen[-1][2]['model']=='slow')
        next_revision=save('new-model')
        abandoned=request()[1]['modelTest']
        assert abandoned['stale'] and abandoned['status']=='unknown' and not abandoned['busy']
        assert start(next_revision)[0]==200
        assert finished()['revision']==next_revision and finished()['status']=='ok'
        revision=save('slow');assert start(revision,0)[0]==200
        wait(lambda:seen[-1][2]['model']=='slow')
        code,_=request('/api/settings/proxy',{'revision':0,'mode':'direct'})
        assert code==200 and request()[1]['modelTest']['stale']
        assert start(revision,0)[0]==409
        assert start(revision,1)[0]==200
        result=finished()
        assert result['status']=='ok' and result['proxyRevision']==1 and not result['stale']
        print('PASS model and proxy changes obsolete old probes and permit an immediate current probe',flush=True)
    finally:
        proc.terminate();proc.wait(timeout=10);log.close();server.shutdown();server.server_close()
        assert proc.returncode==0
