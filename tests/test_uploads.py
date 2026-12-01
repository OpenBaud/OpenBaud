"""Real C upload/HTTP/connector tests; fake Codex and temporary files only."""
import concurrent.futures
import hashlib
import http.client
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
TOKEN = 'attachment-fixture-token'
MIB = 1024 * 1024

def run():
    with tempfile.TemporaryDirectory(prefix='gw-upload-test-') as tmp:
        tmp = Path(tmp)
        directory = tmp/'uploads'; directory.mkdir(mode=0o700)
        stale = directory/('a'*32+'.part'); stale.write_text('unfinished')
        stale_meta = directory/('b'*32+'.meta'); stale_meta.write_text('unfinished')
        with socket.socket() as sock:
            sock.bind(('127.0.0.1',0)); port = sock.getsockname()[1]
        env = dict(os.environ, GW_TOKEN=TOKEN, GW_UPLOAD_DIR=str(directory), FAKE_STATE=str(tmp/'boots'))
        image_input_enabled = env.get('GW_IMAGE_INPUT', '1') == '1'
        fake = ROOT/'tests/fake_codex.py'; fake.chmod(0o755)
        log = (tmp/'log').open('w+')
        proc = subprocess.Popen([str(ROOT/'tests/event_fixture'),str(port),str(fake),str(tmp)], env=env, stdout=log, stderr=log)
        def request(path, body=None, token=TOKEN, setup=False):
            conn = http.client.HTTPConnection('127.0.0.1',port,timeout=5)
            payload = json.dumps(body).encode() if isinstance(body,dict) else body
            try:
                headers={'X-GW-Token':token}
                if setup:headers['X-GW-Setup']='1'
                conn.request('POST' if body is not None else 'GET',path,payload,headers)
                response = conn.getresponse(); raw = response.read()
                return response.status, json.loads(raw) if 'json' in response.getheader('Content-Type','') else raw
            finally: conn.close()
        def create(size=4, name='sample.txt', mime='text/plain'):
            code,data = request('/api/uploads',dict(name=name,size=size,mime=mime))
            assert code==200,(code,data)
            return data['id']
        def upload(content,name='sample.txt',mime='text/plain'):
            ident=create(len(content),name,mime)
            for offset in range(0,len(content),48*1024):
                chunk=content[offset:offset+48*1024]
                code, result = request('/api/uploads/'+ident+'/'+str(offset),chunk)
                assert code==200 and result['offset']==offset+len(chunk),(code,result)
            code,result=request('/api/uploads/'+ident+'/complete',{})
            assert code==200,(code,result)
            return ident,result
        try:
            until=time.monotonic()+6
            while True:
                try:
                    code,status=request('/api/status')
                    if code==200 and status['conn']['state']=='ready':break
                except OSError:pass
                assert proc.poll() is None and time.monotonic()<until
                time.sleep(.025)
            assert status['uploads']['maxFileBytes']==10*MIB and status['uploads']['maxFiles']==5
            assert status['uploads']['imageInput'] is image_input_enabled
            for path,body in [('/api/uploads',{}),('/api/uploads/'+'c'*32,None),('/api/uploads/'+'c'*32+'/content',None),('/api/uploads/'+'c'*32+'/0',b'123')]:
                assert request(path,body,token='')[0]==401
            for name in ('../x','a/b','a\\b','a\nX','x'*256):
                assert request('/api/uploads',dict(name=name,size=4))[0]==400
            for size in (0,-1,10*MIB+1,1.5,'4'):
                assert request('/api/uploads',dict(name='a',size=size))[0]==400
            ident=create()
            assert not stale.exists() and not stale_meta.exists()
            assert request('/api/uploads/'+ident+'/complete',{})[0]==409
            assert request('/api/uploads/'+ident+'/1',b'x')[0]==409
            assert request('/api/uploads/'+ident+'/0',b'x'*(48*1024+1))[0]==400
            assert request('/api/uploads/'+ident+'/0',b'ab')[0]==200
            assert request('/api/uploads/'+ident+'/0',b'ab')[0]==409
            assert request('/api/uploads/'+ident+'/2',b'cd')[0]==200
            assert request('/api/uploads/'+ident+'/complete',{})[0]==200
            assert request('/api/uploads/'+ident+'/content')[1]==b'abcd'
            assert request('/api/uploads/'+ident+'/delete',{})[0]==200
            assert request('/api/uploads/'+ident+'/content')[0]==404
            retry = dict(name='retry.txt', size=4, mime='text/plain', requestId='9'*32)
            code, first = request('/api/uploads', retry)  # Caller retries without using this response.
            assert code == 200 and first['offset'] == 0
            code, second = request('/api/uploads', retry)
            assert code == 200 and second['id'] == first['id'] and second['offset'] == 0
            assert request('/api/library')[1]['storage']['pendingBytes'] == 4
            assert request('/api/uploads', dict(retry, size=5))[0] == 409
            path = '/api/uploads/' + second['id']
            assert request(path+'/0', b'ab')[0] == 200
            code, resumed = request('/api/uploads', retry)
            assert code == 200 and resumed['id'] == first['id'] and resumed['offset'] == 2
            assert request(path+'/2', b'cd')[0] == 200
            assert request(path+'/complete', {})[0] == 200
            assert request(path+'/content')[1] == b'abcd'
            assert request('/api/library')[1]['storage']['pendingBytes'] == 0
            assert request(path+'/delete', {})[0] == 200

            slots=[create() for _ in range(16)]
            assert request('/api/uploads',dict(name='x',size=4))[0]==429
            for ident in slots:assert request('/api/uploads/'+ident+'/delete',{})[0]==200
            fifo=create()
            fifo_path=directory/(fifo+'.part');fifo_path.unlink();os.mkfifo(fifo_path)
            start=time.monotonic()
            assert request('/api/uploads/'+fifo+'/0',b'test')[0]==503
            assert time.monotonic()-start<2
            assert request('/api/uploads/'+fifo+'/delete',{})[0]==200
            print('PASS upload auth, name/size/chunk bounds, duplicate offsets, cancel and pending quota',flush=True)

            # All bytes, including NUL, must survive request parsing and streamed download.
            content=bytes(range(256))*40960
            ident,file=upload(content,'边界 10MB.bin')
            assert file['size']==10*MIB and not file['image']
            assert hashlib.sha256(request('/api/uploads/'+ident+'/content')[1]).digest()==hashlib.sha256(content).digest()
            slow=socket.create_connection(('127.0.0.1',port));slow.setsockopt(socket.SOL_SOCKET,socket.SO_RCVBUF,4096)
            slow.sendall(('GET /api/uploads/'+ident+'/content HTTP/1.1\r\nHost: localhost\r\nX-GW-Token: '+TOKEN+'\r\n\r\n').encode())
            try:
                with concurrent.futures.ThreadPoolExecutor() as pool:
                    start=time.monotonic();results=list(pool.map(lambda _:request('/api/status')[0],range(20)))
                    assert results==[200]*20 and time.monotonic()-start<2
            finally:slow.close()
            # A symlink cannot expose arbitrary files, even with valid metadata.
            data_path=directory/(ident+'.data'); data_path.unlink(); data_path.symlink_to(tmp/'log')
            assert request('/api/uploads/'+ident+'/content')[0]==404
            assert request('/api/threads/fixture/turns',dict(text='test',attachments=[ident]))[0]==404
            data_path.unlink(); data_path.write_bytes(content)
            print('PASS 10MB binary round trip, slow-download fairness, and symlink rejection',flush=True)

            png=b'\x89PNG\r\n\x1a\n'+b'fixture'
            image,image_meta=upload(png,'image.png','image/png')
            assert image_meta['image'] and image_meta['mime']=='image/png'
            bad=create(4,'fake.png','image/png')
            assert request('/api/uploads/'+bad+'/0',b'nope')[0]==200
            assert request('/api/uploads/'+bad+'/complete',{})[0]==415
            assert request('/api/uploads/'+bad+'/delete',{})[0]==200
            second,_=upload(content,'second.bin')
            assert request('/api/threads/fixture/turns',dict(text='test',attachments=[ident,second,image]))[0]==400
            assert request('/api/threads/fixture/turns',dict(text='test',attachments=[image,image]))[0]==400
            assert request('/api/threads/fixture/turns',dict(text='test',attachments=[image]*6))[0]==400
            assert request('/api/threads/fixture/turns',dict(text='',attachments=[ident,second]))[0]==200
            time.sleep(.25)
            received=json.loads((tmp/'boots.input.json').read_text())
            assert len(received)==4 and received[0]['text']==''
            assert not any('[GW-AGENT delivery context' in (x.get('text') or '') for x in received)
            contexts=json.loads((tmp/'boots.context.json').read_text())
            assert '--thread fixture .' in contexts['gateway.file-delivery']['value'] and 'gateway.response-presentation' in contexts
            assert '[GW-AGENT attachments]' in received[1]['text'] and str(data_path) in received[1]['text']
            assert received[2]['type']=='mention' and received[2]['name']=='边界 10MB.bin'
            assert received[2]['path']==str(data_path)
            code,history=request('/api/threads/fixture/items')
            row=next(item for item in history['items'] if item['type']=='user_message')
            assert code==200 and row['input']==[] and [f['id'] for f in row['attachments']]==[ident,second],history
            assert 'path' not in row['attachments'][0]
            assert request('/api/threads')[1]['threads'][0]['title']=='边界 10MB.bin'
            assert request('/api/threads/fixture/turns',dict(text='附件会话标题',attachments=[ident]))[0]==200
            time.sleep(.25)
            assert request('/api/threads')[1]['threads'][0]['title']=='附件会话标题'
            assert request('/api/uploads/'+ident+'/delete',{})[0]==409
            assert request('/api/uploads/'+image+'/delete',{})[0]==200
            image,_=upload(png,'image.png','image/png')
            assert request('/api/threads/fixture/turns',dict(text='',attachments=[image]))[0]==200
            received=json.loads((tmp/'boots.input.json').read_text())
            assert received[-1]['type']==('localImage' if image_input_enabled else 'mention'),received
            assert received[-1]['path']==str(directory/(image+'.data')),received
            code,history=request('/api/threads/fixture/items')
            row=next(item for item in history['items'] if item['type']=='user_message')
            assert code==200 and row['attachments'][0]['id']==image and row['attachments'][0]['image'],history
            until=time.monotonic()+2
            while request('/api/status')[1]['conn']['state']!='ready':
                assert time.monotonic()<until
                time.sleep(.02)
            print('PASS image sniffing, aggregate limits, attachment-only turns, real connector mapping and clean history',flush=True)
            rejected,_=upload(b'rejected draft')
            assert request('/api/threads/fixture/turns',dict(text='reject-attachments',attachments=[ident,rejected]))[0]==502
            assert request('/api/uploads/'+rejected+'/delete',{})[0]==200
            assert request('/api/uploads/'+ident+'/delete',{})[0]==409, 'existing history still owns this file'
            abandoned,_=upload(b'abandoned draft')
            conn=http.client.HTTPConnection('127.0.0.1',port,timeout=5)
            try:
                conn.request('POST','/api/threads/fixture/turns',
                    json.dumps(dict(text='reject-attachments',attachments=[abandoned])),
                    {'X-GW-Token':TOKEN,'Content-Type':'application/json'})
                until=time.monotonic()+2
                while request('/api/status')[1]['conn']['state']!='turn_running':
                    assert time.monotonic()<until
                    time.sleep(.01)
            finally: conn.close()
            until=time.monotonic()+2
            while (code:=request('/api/uploads/'+abandoned+'/delete',{})[0])==409:
                assert time.monotonic()<until
                time.sleep(.02)
            assert code==200, code
            print('PASS rejected turns release only new attachment references, even after browser disconnect',flush=True)
            office=create(4,'sample.xlsx','application/vnd.openxmlformats-officedocument.spreadsheetml.sheet')
            assert request('/api/uploads/'+office+'/delete',{})[0]==200
            # Generated results are explicit, authenticated snapshots, never host paths.
            route='/api/threads/fixture/files'
            assert request(route,token='')[0]==401
            assert request(route)[1]['files']==[]
            result_id,result_meta=upload(b'original-result','结果.tar.gz')
            assert request(route,{'id':result_id})[0]==403
            assert request(route,{'path':'/etc/shadow'},setup=True)[0]==400
            assert request('/api/threads/bad.name/files',{'id':result_id},setup=True)[0]==400
            assert request(route,{'id':'f'*32},setup=True)[0]==404
            for _ in range(2):
                code,published=request(route,{'id':result_id},setup=True)
                assert code==200 and published['threadId']=='fixture' and published['id']==result_id
            assert request('/api/threads/other/files',{'id':result_id},setup=True)[0]==409
            assert request('/api/threads/other/files')[1]['files']==[]
            assert len(request(route)[1]['files'])==1
            assert request('/api/uploads/'+result_id+'/delete',{})[0]==409
            assert request('/api/uploads/'+result_id+'/content')[1]==b'original-result'
            source=tmp/'export.bin';source.write_bytes(bytes(range(256))*300)
            cli_env=dict(env,GW_AGENT_URL='http://127.0.0.1:'+str(port))
            cli=subprocess.run([str(ROOT/'gw-agent'),'--file','publish',str(source),'--thread','cli-thread'],env=cli_env,stdout=subprocess.PIPE,stderr=subprocess.PIPE,timeout=15)
            assert cli.returncode==0,cli.stderr.decode()
            cli_meta=json.loads(cli.stdout);assert cli_meta['name']=='export.bin' and cli_meta['threadId']=='cli-thread'
            source.write_bytes(b'changed after publishing')
            assert request('/api/uploads/'+cli_meta['id']+'/content')[1]==bytes(range(256))*300
            alias=tmp/'alias.bin';alias.symlink_to(source)
            fifo_source=tmp/'source.fifo';os.mkfifo(fifo_source)
            for invalid in (alias,fifo_source,tmp/'missing'):
                assert subprocess.run([str(ROOT/'gw-agent'),'--file','publish',str(invalid),'--thread','cli-thread'],env=cli_env,stdout=subprocess.PIPE,stderr=subprocess.PIPE,timeout=3).returncode!=0
            for i in range(63):
                rid,_=upload(b'x','result-'+str(i))
                assert request(route,{'id':rid},setup=True)[0]==200
            extra,_=upload(b'x','overflow')
            assert request(route,{'id':extra},setup=True)[0]==507
            assert request('/api/uploads/'+extra+'/delete',{})[0]==200
            assert len(request(route)[1]['files'])==64
            print('PASS file delivery CLI, immutable snapshots, auth, explicit thread binding, idempotence and bounded results',flush=True)
            # Valid indexed files must still count against quota after restart.
            for index in range(26):
                filler = '%032x' % index
                with (directory/(filler+'.data')).open('wb') as sparse:
                    sparse.truncate(10*MIB)
                (directory/(filler+'.json')).write_text(json.dumps({
                    'id':filler, 'name':'quota-%d.bin' % index, 'mime':'application/octet-stream',
                    'size':10*MIB, 'image':False, 'kept':True, 'createdAt':int(time.time())}))
            proc.terminate();proc.wait(timeout=float(os.environ.get('GW_TEST_EXIT_TIMEOUT','5')))
            assert proc.returncode==0
            proc=subprocess.Popen([str(ROOT/'tests/event_fixture'),str(port),str(fake),str(tmp)],env=env,stdout=log,stderr=log)
            until=time.monotonic()+5
            while True:
                try:
                    if request('/api/status')[0]==200:break
                except OSError:pass
                assert time.monotonic()<until
                time.sleep(.025)
            assert request('/api/uploads/'+ident+'/delete',{})[0]==409
            assert request('/api/uploads',dict(name='full.txt',size=4))[0]==507
            assert request('/api/uploads/'+ident+'/content')[1]==content
            assert len(request(route)[1]['files'])==64
            assert request('/api/threads/cli-thread/files')[1]['files'][0]['id']==cli_meta['id']
            assert request('/api/uploads/'+result_id+'/content')[1]==b'original-result'
            assert request(route,{'id':result_id},setup=True)[0]==200
            print('PASS Office MIME types, persisted pins, restart recovery and 256MB storage quota',flush=True)
        finally:
            proc.terminate()
            try:proc.wait(timeout=float(os.environ.get('GW_TEST_EXIT_TIMEOUT','5')))
            except subprocess.TimeoutExpired:proc.kill();proc.wait()
            log.seek(0);output=log.read();log.close()
            assert proc.returncode==0,output
            assert not any(marker in output for marker in ('AddressSanitizer','runtime error:')),output

if __name__=='__main__':run()
