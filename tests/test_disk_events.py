"""Stall real attachment syscalls and verify HTTP/SSE remain responsive."""
from concurrent.futures import ThreadPoolExecutor
import http.client
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
for kind in ('write','read'):
    with tempfile.TemporaryDirectory(prefix='gw-slow-disk-') as directory:
        temp = Path(directory)
        with socket.socket() as sock:
            sock.bind(('127.0.0.1',0));port=sock.getsockname()[1]
        preload=':'.join(filter(None,(os.environ.get('GW_TEST_PRELOAD_PREFIX'),str(ROOT/'tests/slow_fs.so'))))
        env=dict(os.environ,LD_PRELOAD=preload,GW_UPLOAD_DIR=str(temp/'uploads'),
                 GW_SLOW_KIND=kind,GW_SLOW_MARKER=str(temp/'blocked'))
        with (temp/'log').open('w+') as log:
            proc=subprocess.Popen([str(ROOT/'tests/httpd_fixture'),str(port)],env=env,stdout=log,stderr=log)
            def request(path,body=None):
                conn=http.client.HTTPConnection('127.0.0.1',port,timeout=5)
                try:
                    data=json.dumps(body).encode() if isinstance(body,dict) else body
                    conn.request('POST' if body is not None else 'GET',path,data)
                    response=conn.getresponse();raw=response.read()
                    return response.status,json.loads(raw) if 'json' in response.getheader('Content-Type','') else raw
                finally:
                    conn.close()
            try:
                until=time.monotonic()+4
                while True:
                    try:
                        if request('/api/status')[0]==200:break
                    except OSError:pass
                    assert proc.poll() is None and time.monotonic()<until
                    time.sleep(.02)
                content=b'async-disk-test'*3000
                code,meta=request('/api/uploads',{'name':'test.bin','size':len(content)})
                assert code==200
                ident=meta['id']
                if kind=='read':
                    assert request('/api/uploads/'+ident+'/0',content)[0]==200
                    assert request('/api/uploads/'+ident+'/complete',{})[0]==200
                sse=http.client.HTTPConnection('127.0.0.1',port,timeout=1)
                sse.request('GET','/api/events');stream=sse.getresponse()
                assert stream.status==200
                with ThreadPoolExecutor() as pool:
                    blocked=pool.submit(request,'/api/uploads/'+ident+('/0' if kind=='write' else '/content'),
                                        content if kind=='write' else None)
                    until=time.monotonic()+3
                    while not (temp/'blocked').exists():
                        assert time.monotonic()<until
                        time.sleep(.01)
                    started=time.monotonic()
                    for path in ('/api/status','/','/api/threads'):
                        assert request(path)[0]==200
                    while stream.readline().strip()!=b'event: fixture_tick':
                        assert time.monotonic()-started<.6
                    elapsed=time.monotonic()-started
                    assert elapsed<.6,elapsed
                    assert not blocked.done(), 'Fault injection did not overlap HTTP checks'
                    code,result=blocked.result()
                    assert code==200
                    if kind=='read':assert result==content
                stream.close();sse.close()
                print(f'PASS actual slow attachment {kind}: unrelated HTTP/RPC/SSE responsive ({elapsed:.3f}s)',flush=True)
            finally:
                proc.terminate();proc.wait(timeout=5)
                assert proc.returncode==0
