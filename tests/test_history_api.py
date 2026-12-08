"""Device history end to end (docs/91 §8, §11): a loopback Modbus TCP device,
the real HTTP fixture, disk thread and plugin runtime in a private home.
Never touches production instances, field devices or the gateway history volume."""
import argparse,datetime,json,os,signal,socket,struct,subprocess,tempfile,threading,time,urllib.error,urllib.parse,urllib.request
from pathlib import Path
from test_plugin_lifecycle import create_registry_cli

ROOT=Path(__file__).resolve().parents[1]

class Device:
    """FC03 holding registers: 0-1 float32 temperature, 2 uint16 read counter."""
    def __init__(self):
        self.mode='normal';self.reads=0;self.stop=False
        self.listener=socket.socket();self.listener.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1)
        self.listener.bind(('127.0.0.1',0));self.listener.listen();self.listener.settimeout(.1);self.port=self.listener.getsockname()[1]
        self.thread=threading.Thread(target=self.run,daemon=True);self.thread.start()
    def run(self):
        while not self.stop:
            try:peer,_=self.listener.accept()
            except socket.timeout:continue
            threading.Thread(target=self.serve,args=(peer,),daemon=True).start()
    def serve(self,peer):
        peer.settimeout(.2)
        with peer:
            data=b''
            while not self.stop:
                try:chunk=peer.recv(256)
                except socket.timeout:continue
                except OSError:return
                if not chunk:return
                data+=chunk
                while len(data)>=6 and len(data)>=6+struct.unpack('>H',data[4:6])[0]:
                    size=6+struct.unpack('>H',data[4:6])[0];frame,data=data[:size],data[size:]
                    unit,fc,address,count=struct.unpack('>BBHH',frame[6:12])
                    if self.mode=='exception':body=bytes((unit,fc|128,4))
                    else:
                        self.reads+=1
                        regs=struct.pack('>fH',20.0+self.reads/10,self.reads)
                        payload=regs[address*2:(address+count)*2];body=bytes((unit,fc,len(payload)))+payload
                    try:peer.sendall(frame[:4]+struct.pack('>H',len(body))+body)
                    except OSError:return
    def close(self):
        self.stop=True;self.thread.join(2);self.listener.close()

def free_port():
    with socket.socket() as s:s.bind(('127.0.0.1',0));return s.getsockname()[1]

class Gateway:
    def __init__(self,home,history):
        self.home=home;self.port=free_port();self.token='history-fixture-token';self.process=None
        (home/'.codex').mkdir(exist_ok=True);(home/'device-type').write_text('fixture')
        (home/'device-config').write_text(json.dumps({'fixture':{'file-map':{}}}))
        self.env=dict(os.environ,HOME=str(home),CODEX_HOME=str(home/'.codex'),GW_PLUGIN_USER_HOME=str(home),GW_PLUGIN_HOME=str(home/'gateway'),
                      GW_DEVICE_CONFIG=str(home/'device-config'),GW_DEVICE_TYPE=str(home/'device-type'),GW_UPLOAD_DIR=str(home/'uploads'),
                      GW_CODEX_BIN=create_registry_cli(home),GW_TOKEN=self.token,GW_PLUGIN_SDK=str(ROOT/'sdk'),GW_PLUGIN_URL='http://127.0.0.1:%d/api/plugins'%self.port,
                      GW_HISTORY_COMMIT_MS='200',GW_TEST_CARD_THREAD='history-thread',
                      GW_HISTORY_FLASH_SYS=str(home/'flash'),GW_HISTORY_FLASH_STEP_MS='1000',
                      GW_TEST_CARD_TURN_LOG=str(home/'turn.json'),GW_TEST_HISTORY_PATH=str(home/'items.json'))
        self.env.pop('GW_HISTORY_DIR',None)
        if history:self.env['GW_HISTORY_DIR']=str(history)
    def start(self,fixture):
        self.errors=tempfile.TemporaryFile()
        self.process=subprocess.Popen([str(fixture),str(self.port)],env=self.env,stdout=self.errors,stderr=subprocess.STDOUT)
        end=time.monotonic()+15
        while True:
            try:return self.get('/api/history/status')
            except OSError:
                assert time.monotonic()<end and self.process.poll() is None,'fixture did not start';time.sleep(.05)
    def stop(self):
        self.process.send_signal(signal.SIGTERM);self.process.wait(timeout=30)
        self.errors.seek(0);log=self.errors.read().decode(errors='replace');self.errors.close()
        assert self.process.returncode==0,(self.process.returncode,log[-2000:])
        assert 'AddressSanitizer' not in log and 'runtime error:' not in log,log[-2000:]
        return log
    def request(self,path,body=None,expected=200,setup=False):
        headers={'X-GW-Token':self.token}
        if body is not None:headers['Content-Type']='application/json'
        if setup:headers['X-GW-Setup']='1'
        request=urllib.request.Request('http://127.0.0.1:%d%s'%(self.port,path),data=None if body is None else json.dumps(body).encode(),headers=headers)
        try:
            with urllib.request.urlopen(request,timeout=35) as r:code=r.status;data=json.load(r)
        except urllib.error.HTTPError as e:code=e.code;data=json.load(e)
        assert code==expected,(path,code,data);return data
    def get(self,path,expected=200):return self.request(path,expected=expected)
    def post(self,path,body,expected=200):return self.request(path,body,expected)
    def action(self,verb,expected=200,**kw):return self.request('/api/plugins',dict(action=verb,**kw),expected,setup=True)

def wait(what,probe,timeout=15):
    end=time.monotonic()+timeout;last=None
    while time.monotonic()<end:
        last=probe()
        if last:return last
        time.sleep(.05)
    raise AssertionError(('timeout',what,last))

def main():
    parser=argparse.ArgumentParser();parser.add_argument('--fixture',type=Path,default=ROOT/'tests/httpd_fixture');args=parser.parse_args()
    subprocess.run([str(args.fixture.resolve()), '--check-history-scope'], check=True)
    (ROOT/'.build').mkdir(exist_ok=True)
    device=Device()
    with tempfile.TemporaryDirectory(prefix='gw-history-api-',dir=ROOT/'.build') as temp:
        home=Path(temp);history=home/'history'
        # Without a configured directory nothing is recorded and every read says so.
        gw=Gateway(home,None);status=gw.start(args.fixture)
        assert status['enabled'] is False and status['state']=='disabled',status
        assert gw.post('/api/history/latest', {'action':'status'}, 409)['code']=='disabled'
        print('PASS history dispatch follows the route and enforces app scope on the storage owner',flush=True)
        m=status['manage'];assert not m['canEnable'] and '未开放' in m['reason'] and m['source'] is None,m   # fixtures never page-enable by default
        assert gw.request('/api/history/manage',{'action':'enable','quotaMb':512},409,setup=True)['code']=='cannot_enable'
        assert gw.get('/api/history/datasets',409)['code']=='disabled'
        assert gw.post('/api/history/query',{'seriesIds':['x'],'fromMs':0,'toMs':1},409)['code']=='disabled'
        body=dict(jsonrpc='2.0',id=1,method='tools/call',params=dict(name='gateway_history',arguments=dict(action='summary')))
        result=gw.request('/api/plugins/mcp',body,200,setup=True)['result']
        assert result['isError'] and json.loads(result['content'][0]['text'])['code']=='disabled',result
        gw.stop()
        # A configured directory that does not exist is never created behind the operator's back.
        gw=Gateway(home,history);status=gw.start(args.fixture)
        assert status['state']=='unavailable' and not history.exists(),status
        gw.stop();print('PASS disabled and missing history directory',flush=True)

        # A required history volume (docs/91 §9.2) that is not mounted: the directory below the mount
        # point is on the root partition, so nothing is written there; a malformed identity is refused too.
        history.mkdir()
        wrong_volume='未挂载' if history.stat().st_dev==Path('/').stat().st_dev else '身份不符'
        for uuid,reason in (('0f0e0d0c-0b0a-0908-0706-050403020100',wrong_volume),('not-a-uuid','无效')):
            gw=Gateway(home,history);gw.env['GW_HISTORY_VOLUME_UUID']=uuid;status=gw.start(args.fixture)
            assert status['state']=='unavailable' and reason in status['error'] and 'volumeUuid' not in status and not any(history.iterdir()),status
            assert gw.get('/api/history/datasets',409)['code']=='unavailable';gw.stop()
        print('PASS required history volume: unmounted or misidentified volume is never written',flush=True)

        # A stand-in for the disk's sysfs directory (stat, eMMC life estimates), docs/91 §9.3.
        flash=home/'flash';(flash/'device').mkdir(parents=True)
        sectors=lambda n:(flash/'stat').write_text('0 0 0 0 0 0 %d 0 0 0 0\n'%n)
        sectors(1000);(flash/'device'/'life_time').write_text('0x01 0x00\n');(flash/'device'/'pre_eol_info').write_text('0x01\n')
        gw=Gateway(home,history);status=gw.start(args.fixture)
        assert status['enabled'] is True and status['state']=='ready' and status['commitMs']==200,status
        points=[dict(key='temp',name='温度',unit='℃',function=3,address=0,type='float32',byteOrder='ABCD'),
                dict(key='count',name='计数',function=3,address=2,type='uint16',byteOrder='AB')]
        definition=dict(id='history-meter',name='History meter',version='1.0.0',protocol='modbus-tcp',points=points)
        package=gw.action('native.save',definition=definition)
        config=dict(channels={'device':dict(transport='tcp',host='127.0.0.1',port=device.port)},unitId=1,pollInterval=.2,timeoutMs=300)
        instance=gw.action('instance.save',plugin=package['id'],name='1 号表',enabled=True,config=config,history=True)
        assert instance['history'] is True,instance
        listing=wait('dataset',lambda:(lambda d:d if d['total']==1 else None)(gw.get('/api/history/datasets')))
        dataset=listing['items'][0]
        assert dataset['sourceInstanceId']==instance['id'] and dataset['name']=='1 号表' and dataset['seriesCount']==2,dataset
        assert gw.get('/api/history/datasets?search=%s'%urllib.parse.quote('号表'))['total']==1
        assert gw.get('/api/history/datasets?search=nomatch')['total']==0
        series=gw.get('/api/history/datasets/%s/series'%dataset['id'])['items']
        by={s['key']:s for s in series};assert set(by)=={'temp','count'},series
        assert by['temp']['unit']=='℃' and by['temp']['name']=='温度' and by['temp']['type']=='f64' and by['temp']['schemaRevision']==1
        assert by['count']['expectedMs']==200 and by['count']['maxGapMs']==5600 and by['count']['levels'][:3]==['raw','s10','m1'],by['count']
        print('PASS acquisition binding: dataset per instance, series per point with unit, contract and levels',flush=True)

        ids=[by['count']['id'],by['temp']['id']]
        wait('samples',lambda:device.reads>=15)
        latest=wait('latest',lambda:(lambda l:l if l['items'][0]['lastGood'] and l['items'][0]['lastGood']['value']>=10 else None)(gw.post('/api/history/latest',{'seriesIds':ids})))
        count_latest=latest['items'][0];assert count_latest['durable'] is True and count_latest['lastObserved']['quality']=='good'
        assert abs(latest['items'][1]['lastGood']['value']-(20+count_latest['lastGood']['value']/10))<1e-4,latest  # one read, one batch
        now=int(time.time()*1000)
        result=gw.post('/api/history/query',{'schemaVersion':1,'seriesIds':ids[:1],'fromMs':now-120000,'toMs':now+1000,'viewportWidth':960})
        col={name:i for i,name in enumerate(result['columns'])};one=result['series'][0]
        assert one['status']=='ok' and one['level']=='raw' and one['seriesId']==ids[0],one
        values=[row[col['last']] for row in one['buckets']];counts=[row[col['count']] for row in one['buckets']]
        assert values==sorted(values) and len(set(values))==len(values) and sum(counts)==len(values) and len(values)>=10,values
        assert all(row[col['first']]==row[col['last']] and row[col['good']]==1 for row in one['buckets'])
        assert values[-1]<=device.reads
        print('PASS every completed poll is one raw sample; query returns them in order without duplicates',flush=True)

        # Failed reads are recorded as failures: no value, bad quality, last good value kept.
        device.mode='exception'
        failed=wait('failure',lambda:(lambda l:l if l['items'][0]['lastObserved']['quality']=='bad' else None)(gw.post('/api/history/latest',{'seriesIds':ids})))
        observed,good=failed['items'][0]['lastObserved'],failed['items'][0]['lastGood']
        assert observed['value'] is None and good['quality']=='good' and good['value']>=values[-1] and observed['timeMs']>good['timeMs'],failed
        device.mode='normal'
        wait('recovery',lambda:gw.post('/api/history/latest',{'seriesIds':ids})['items'][0]['lastObserved']['quality']=='good')
        now=int(time.time()*1000)
        row=gw.post('/api/history/query',{'seriesIds':ids[:1],'fromMs':now-120000,'toMs':now+1000,'resolution':'s10','viewportWidth':960})['series'][0]
        assert row['level']=='s10' and sum(b[col['bad']] for b in row['buckets'])>=1 and sum(b[col['good']] for b in row['buckets'])>=len(values),row
        print('PASS read failures keep the last good value and are counted as bad samples',flush=True)

        slower=dict(config,pollInterval=.4)
        gw.action('instance.save',id=instance['id'],plugin=package['id'],name=instance['name'],enabled=True,config=slower)
        def after_cadence_change():
            return next((s for s in gw.get('/api/history/datasets/%s/series'%dataset['id'])['items']
                         if s['id']==ids[0] and s['expectedMs']==400),None)
        updated=wait('history cadence',after_cadence_change)
        assert updated['maxGapMs']==6200 and 's10' in updated['levels'],updated
        print('PASS cadence changes update the existing series and its gap threshold',flush=True)

        # Rename keeps the identity; a restarted instance is a new acquisition epoch.
        gw.action('instance.save',id=instance['id'],plugin=package['id'],name='1 号表（东）',enabled=True,config=config)
        wait('rename',lambda:gw.get('/api/history/datasets')['items'][0]['name']=='1 号表（东）')
        before=device.reads;wait('restart samples',lambda:device.reads>=before+5)
        renamed=gw.get('/api/history/datasets/%s/series'%dataset['id'])['items']
        assert sorted(s['id'] for s in renamed)==sorted(s['id'] for s in series)
        now=int(time.time()*1000)
        row=gw.post('/api/history/query',{'seriesIds':ids[:1],'fromMs':now-120000,'toMs':now+1000,'resolution':'raw'})['series'][0]
        assert any(i['kind']=='epoch' for i in row['intervals']),row['intervals']
        print('PASS rename keeps series identity; instance restart starts a new epoch',flush=True)

        # Restart the gateway with the device offline: history and latest readings are still there.
        gw.action('instance.save',id=instance['id'],plugin=package['id'],name='1 号表（东）',enabled=False,config=config)
        time.sleep(.3)
        committed=gw.post('/api/history/latest',{'seriesIds':ids})
        log=gw.stop();assert '设备历史已启动' in log,log[-1000:]
        gw=Gateway(home,history);status=gw.start(args.fixture);assert status['state']=='ready' and status['datasets']==1,status
        again=gw.post('/api/history/latest',{'seriesIds':ids})
        assert again['items'][0]['lastObserved']==committed['items'][0]['lastObserved'],(again,committed)
        now=int(time.time()*1000)
        row=gw.post('/api/history/query',{'seriesIds':ids[:1],'fromMs':now-600000,'toMs':now+1000,'resolution':'raw'})['series'][0]
        assert sum(b[col['count']] for b in row['buckets'])>=len(values)
        print('PASS restart: committed samples and latest readings survive without the device',flush=True)

        # A new unit is a new schema revision; the old revision keeps its data and id.
        points[0]['unit']='°F';definition['version']='1.0.1'
        package=gw.action('native.save',definition=definition,baseHash=gw.action('plugin.get',id=definition['id'])['baseHash'])
        gw.action('instance.save',id=instance['id'],plugin=package['id'],name='1 号表（东）',enabled=True,config=config)
        def revised():
            rows=gw.get('/api/history/datasets/%s/series'%dataset['id'])['items']
            temp=next(s for s in rows if s['key']=='temp')
            return rows if temp['schemaRevision']==2 else None
        current=wait('revision',revised)
        temp=next(s for s in current if s['key']=='temp');assert temp['unit']=='°F' and temp['id']!=by['temp']['id'] and len(current)==2
        everything=gw.get('/api/history/datasets/%s/series?includeRetired=1'%dataset['id'])['items']
        old=next(s for s in everything if s['id']==by['temp']['id']);assert old['retired'] is True and old['unit']=='℃' and len(everything)==3
        assert next(s for s in current if s['key']=='count')['id']==by['count']['id']
        now=int(time.time()*1000)
        row=gw.post('/api/history/query',{'seriesIds':[old['id']],'fromMs':now-600000,'toMs':now+1000})['series'][0]
        assert row['unit']=='℃' and sum(b[col['count']] for b in row['buckets'])>=len(values)
        print('PASS unit change opens a new revision, the old revision stays queryable',flush=True)

        # Raw CSV export (docs/91 §12): a background job on the store owner, streamed download, raw rows only.
        now=int(time.time()*1000);sids=[old['id'],by['count']['id']];window=dict(datasetId=dataset['id'],seriesIds=sids,fromMs=now-600000,toMs=now+60000)
        assert gw.request('/api/history/exports',window,403)  # writes need the local page header
        job=gw.request('/api/history/exports',window,200,setup=True)
        assert job['state'] in ('running','done') and job['seriesIds']==sids and job['toMs']<=int(time.time()*1000)+5,job
        done=wait('export',lambda:(lambda j:j if j['state']!='running' else None)(gw.get('/api/history/jobs/%s'%job['id'])))
        assert done['state']=='done' and done['progress']==1 and done['rows']>0 and not done['partiallyUnreadable'],done
        def content(path,expected=200):
            request=urllib.request.Request('http://127.0.0.1:%d%s'%(gw.port,path),headers={'X-GW-Token':gw.token})
            try:
                with urllib.request.urlopen(request,timeout=35) as r:return r.status,r.read()
            except urllib.error.HTTPError as e:return e.code,e.read()
        code,data=content('/api/history/exports/%s/content'%job['id'])
        assert code==200 and len(data)==done['bytes'] and data.startswith(b'\xef\xbb\xbf'),(code,len(data),done)
        lines=data.decode('utf-8-sig').splitlines()
        assert lines[0]=='dataset_id,series_id,name,unit,type,observed_at,source_at,epoch,seq,value,quality,origin',lines[0]
        rows=[line.split(',') for line in lines[1:]];assert len(rows)==done['rows'],(len(rows),done['rows'])
        assert len({(r[1],r[7],r[8]) for r in rows})==len(rows),'duplicate sample identity'
        # Samples still on their way to the store when the job started land after it; compare before a cut.
        at=lambda r:int(datetime.datetime.fromisoformat(r[5].replace('Z','+00:00')).timestamp()*1000)
        cut=done['toMs']-3000
        while any(at(r)==cut for r in rows):cut-=1
        for sid in sids:
            q=gw.post('/api/history/query',{'seriesIds':[sid],'fromMs':done['fromMs'],'toMs':cut,'resolution':'raw','maxVertices':4000})['series'][0]
            assert not q['truncated'],q
            assert sum(1 for r in rows if r[1]==sid and at(r)<cut)==sum(b[col['count']] for b in q['buckets']),sid
        assert {r[3] for r in rows if r[1]==old['id']}=={'℃'} and all(r[0]==dataset['id'] for r in rows)
        listed=gw.get('/api/history/exports?datasetId=%s'%dataset['id'])['items'];assert listed[0]['id']==job['id'],listed
        assert gw.request('/api/history/jobs/%s/cancel'%job['id'],{},200,setup=True)['deleted'] is True
        assert gw.get('/api/history/jobs/%s'%job['id'],404)['code']=='export_not_found'
        assert content('/api/history/exports/%s/content'%job['id'])[0]==404
        # A series that simply started later is not "expired raw"; the whole range is accepted.
        early=gw.request('/api/history/exports',dict(window,fromMs=0),200,setup=True)
        assert gw.request('/api/history/jobs/%s/cancel'%early['id'],{},200,setup=True)
        assert gw.request('/api/history/exports',dict(window,toMs=window['fromMs']),400,setup=True)['code']=='invalid'
        assert gw.request('/api/history/exports',dict(window,seriesIds=['0'*32]),404,setup=True)['code']=='series_not_found'
        assert gw.get('/api/history/jobs/%s'%('f'*32),404)['code']=='export_not_found' and content('/api/history/exports/%s/content'%('f'*32))[0]==404
        print('PASS raw CSV export: background job, streamed download equals raw rows, delete and validation',flush=True)

        # Conversation references (docs/91 §10.2): typed, resolved into a summary for the model, read back as references.
        now=int(time.time()*1000);ref=dict(kind='history',datasetId=dataset['id'],seriesIds=[by['count']['id']],fromMs=now-600000,toMs=now)
        gw.post('/api/threads/history-thread/turns',dict(text='分析一下计数',resources=[ref]))
        params=json.loads((home/'turn.json').read_text());context=params['historyContext']
        assert context.startswith('[GW-AGENT device history v1]\n') and len(context.encode())<=8192,context[:80]
        summary=json.loads(context.split('\n',1)[1]);r0=summary['references'][0];s0=r0['series'][0]
        assert summary['kind']=='device-history' and r0['datasetId']==dataset['id'] and r0['device']==dataset['name'] or r0['device'].startswith('1 号表'),r0
        assert s0['seriesId']==by['count']['id'] and s0['samples']>0 and s0['good']>0 and s0['min']<=s0['last']<=s0['max'] and s0['lastAt'].endswith('Z'),s0
        assert params['text']=='分析一下计数' and not params['attachments']
        gw.post('/api/threads/history-thread/turns',dict(text='',resources=[ref]))  # a reference alone is a message
        assert gw.post('/api/threads/history-thread/turns',dict(text='x',resources=[ref]*5),400)
        assert gw.post('/api/threads/history-thread/turns',dict(text='x',resources=[dict(ref,kind='file')]),400)
        assert gw.post('/api/threads/history-thread/turns',dict(text='x',resources=[dict(ref,datasetId='0'*32)]),404)
        assert gw.post('/api/threads/history-thread/turns',dict(text='x',resources=[dict(ref,seriesIds=[old['id'],'f'*32])]),404)
        assert gw.post('/api/threads/history-thread/turns',dict(text='x',resources=[dict(ref,toMs=ref['fromMs'])]),400)
        item={'type':'userMessage','id':'u1','turnId':'t1','content':[{'type':'text','text':'分析一下计数'},{'type':'text','text':context}]}
        (home/'items.json').write_text(json.dumps({'data':[{'item':item}]}))
        shown=gw.get('/api/threads/history-thread/items')['items'][0]
        assert [x['text'] for x in shown['input']]==['分析一下计数'],shown['input']
        res=shown['resources'][0];assert res['kind']=='history' and res['datasetId']==dataset['id'] and res['seriesIds']==[by['count']['id']] and res['fromMs']==ref['fromMs'],res
        # Plugin devices as references (composer "+" -> 插件): the device as the gateway holds it now, next to history.
        dev=dict(kind='device',instanceId=instance['id'])
        gw.post('/api/threads/history-thread/turns',dict(text='这台表现在怎么样',resources=[dev,ref,dict(kind='plugin',id=instance['plugin'])]))
        params=json.loads((home/'turn.json').read_text());dctx=params['deviceContext']
        assert dctx.startswith('[GW-AGENT plugin devices v1]\n') and len(dctx.encode())<=8192 and params['historyContext'].startswith('[GW-AGENT device history v1]\n'),params.keys()
        dv=json.loads(dctx.split('\n',1)[1]);d0=dv['devices'][0]
        assert dv['kind']=='plugin-devices' and 'gateway_plugins' in dv['note'] and d0['instanceId']==instance['id'] and d0['protocol']=='modbus-tcp',d0
        assert d0['phase']=='running' and d0['enabled'] and d0['pointCount']==2 and d0['recordsHistory'] is True and 'read_status' in d0['tools'] and d0['lastPacketMs']>0,d0
        pts={x['key']:x for x in d0['points']};assert set(pts)=={'temp','count'} and pts['temp']['unit']=='°F' and pts['count']['quality']=='good' and isinstance(pts['count']['value'],(int,float)),pts
        assert d0['pluginId']==instance['plugin']==dv['plugins'][0]['pluginId']
        gw.post('/api/threads/history-thread/turns',dict(text='Edit',resources=[dict(kind='plugin',id='missing-plugin')]),404)
        gw.post('/api/threads/history-thread/turns',dict(text='Edit',resources=[dict(kind='plugin',id=instance['plugin'])]*2),400)
        gw.post('/api/threads/history-thread/turns',dict(text='',resources=[dev]))   # a device alone is a message
        assert 'historyContext' not in json.loads((home/'turn.json').read_text())
        assert gw.post('/api/threads/history-thread/turns',dict(text='x',resources=[dev,dev]),400)
        assert gw.post('/api/threads/history-thread/turns',dict(text='x',resources=[dict(dev,instanceId='0'*32)]),404)
        assert gw.post('/api/threads/history-thread/turns',dict(text='x',resources=[dev,ref,ref,ref,ref]),400)
        item={'type':'userMessage','id':'u2','turnId':'t2','content':[{'type':'text','text':'这台表现在怎么样'},{'type':'text','text':params['historyContext']},{'type':'text','text':dctx}]}
        (home/'items.json').write_text(json.dumps({'data':[{'item':item}]}))
        shown=gw.get('/api/threads/history-thread/items')['items'][0]
        assert [x['text'] for x in shown['input']]==['这台表现在怎么样'] and [r['kind'] for r in shown['resources']]==['history','device','plugin'],shown
        assert shown['resources'][1]=={'kind':'device','instanceId':instance['id'],'name':d0['name'],'plugin':d0['plugin'],'pointCount':2},shown['resources'][1]
        assert shown['resources'][2]==dict(kind='plugin',id=instance['plugin'],name=dv['plugins'][0]['name'],version=dv['plugins'][0]['version'])
        print('PASS conversation references: summary for the model, validation, read back as references; plugin devices with state, points and readings',flush=True)

        # History card block: query definition only, ids checked against the store.
        def mcp(card,error):
            body=dict(jsonrpc='2.0',id=1,method='tools/call',params=dict(name='gateway_cards',arguments=dict(action='publish',key='history-card',card=card)))
            result=gw.request('/api/plugins/mcp',body,200,setup=True)['result'];assert result['isError']==error,result;return json.loads(result['content'][0]['text'])
        block=dict(id='h',type='history',datasetId=dataset['id'],seriesIds=[by['count']['id'],old['id']],range='24h')
        published=mcp(dict(schemaVersion=1,title='History',blocks=[block]),False)
        listed=gw.action('card.list',threadId='history-thread')['cards'];assert listed[0]['spec']['blocks'][0]==block,listed
        mcp(dict(schemaVersion=1,title='History',blocks=[dict(block,seriesIds=['f'*32])]),True)
        mcp(dict(schemaVersion=1,title='History',blocks=[dict(block,range='2d')]),True)
        mcp(dict(schemaVersion=1,title='History',blocks=[dict(block,range=None,fromMs=now,toMs=now-1)]),True)
        fixed=dict(block,fromMs=now-3600000,toMs=now);fixed.pop('range')
        mcp(dict(schemaVersion=1,title='History fixed',blocks=[fixed]),False)
        print('PASS history card block: valid ids publish, unknown ids and bad ranges are refused',flush=True)

        # Model tool gateway_history (docs/91 §11): budgeted reads in the user's time zone, per-turn limits.
        def tool(error=None,**arguments):
            body=dict(jsonrpc='2.0',id=1,method='tools/call',params=dict(name='gateway_history',arguments=arguments))
            result=gw.request('/api/plugins/mcp',body,200,setup=True)['result'];text=result['content'][0]['text'];data=json.loads(text)
            assert result['isError']==bool(error) and (not error or data['code']==error),(arguments,text[:300])
            assert len(text.encode())<=(24576 if arguments.get('budget')=='extended' else 12288),(arguments,len(text.encode()))
            return data
        tools=gw.request('/api/plugins/mcp',dict(jsonrpc='2.0',id=1,method='tools/list'),200,setup=True)['result']['tools']
        assert any(t['name']=='gateway_history' and 'summary' in t['inputSchema']['properties']['action']['enum'] for t in tools)
        assert gw.post('/api/threads/history-thread/turns',dict(text='x',timeZone=dict(name='Asia/Shanghai',offsetMinutes=1000)),400)
        assert gw.post('/api/threads/history-thread/turns',dict(text='x',timeZone=dict(name='a b',offsetMinutes=480)),400)
        gw.post('/api/threads/history-thread/turns',dict(text='时区',timeZone=dict(name='Asia/Shanghai',offsetMinutes=480)))
        found=tool(action='discover',search='号表');d0=found['datasets'][0]
        assert found['timeZone']=='Asia/Shanghai (UTC+08:00)' and d0['datasetId']==dataset['id'] and d0['points']==2 and d0['lastObservedAt'].endswith('+08:00'),found
        listed=tool(action='discover',datasetId=dataset['id'])
        assert {x['seriesId'] for x in listed['series']}=={by['count']['id'],temp['id']} and listed['total']==2,listed
        assert next(x for x in listed['series'] if x['seriesId']==temp['id'])['unit']=='°F' and all(x['levels'][0]=='raw' for x in listed['series'])
        assert len(tool(action='discover',datasetId=dataset['id'],includeRetired=True)['series'])==3
        last=tool(action='latest',datasetId=dataset['id'])['series'];assert len(last)==2 and all(x['quality']=='good' and x['at'].endswith('+08:00') for x in last),last
        # Summary statistics equal the raw samples of the same range; ISO times without an offset are the user's zone.
        start=time.time();before=device.reads;wait('tool samples',lambda:device.reads>=before+150,timeout=90)
        end=int(time.time())-2;local=time.strftime('%Y-%m-%dT%H:%M:%S',time.gmtime(end+8*3600))
        summary=tool(action='summary',seriesIds=[by['count']['id']],to=local,range='2m');ref=summary['queryRef']
        assert ref=={'datasetId':dataset['id'],'seriesIds':[by['count']['id']],'fromMs':end*1000-120000,'toMs':end*1000},ref
        raw=gw.post('/api/history/query',{'seriesIds':[by['count']['id']],'fromMs':ref['fromMs'],'toMs':ref['toMs'],'resolution':'raw','maxVertices':4000})['series'][0]
        rows=raw['buckets'];s1=summary['series'][0];cols=summary['columns']
        assert s1['samples']==sum(b[col['count']] for b in rows) and s1['good']==sum(b[col['good']] for b in rows) and s1['samples']>100,(s1,len(rows))
        assert s1['min']==min(b[col['min']] for b in rows if b[col['min']] is not None) and s1['max']==max(b[col['max']] for b in rows if b[col['max']] is not None)
        assert s1['last']==rows[-1][col['last']] and s1['first']==rows[0][col['first']] and s1['lastAt'].endswith('+08:00') and 0<s1['coverage']<=1,s1
        assert sum(r[cols.index('count')] for r in s1['rows'])==s1['samples'] and summary['truncated'] is False and 1<=len(s1['rows'])<=25,s1['rows']
        assert summary['from']==time.strftime('%Y-%m-%dT%H:%M:%S+08:00',time.gmtime(end-120+8*3600)) and 'unsupported' in summary['exactness']
        both=tool(action='summary',datasetId=dataset['id'],range='10m');assert len(both['series'])==2 and 'omittedSeries' not in both,both
        tool('invalid',action='summary',datasetId=dataset['id'],range='2w')
        tool('invalid',action='summary',datasetId=dataset['id'],start='x')
        tool('too_many_series',action='summary',seriesIds=[by['count']['id'],temp['id'],old['id'],'a'*32,'b'*32])
        tool('dataset_not_found',action='discover',datasetId='0'*32)
        # Raw drilldown: pages cut at whole samples within the byte budget; following nextCursor neither skips nor repeats.
        window=dict(fromMs=int(start*1000),toMs=end*1000);pages=[tool(action='query',seriesIds=[by['count']['id'],temp['id']],resolution='raw',limit=128,**window)]
        assert pages[0]['truncated'] and pages[0]['nextCursor'].startswith('h2:') and pages[0]['budget']['queriesLeft']==2,pages[0].get('budget')
        while pages[-1]['truncated'] and len(pages)<3:pages.append(tool(action='query',cursor=pages[-1]['nextCursor']))
        assert not pages[-1]['truncated'],[len(x['series'][0]['rows']) for x in pages]
        for k,sid in enumerate([by['count']['id'],temp['id']]):
            got=[r for x in pages for r in x['series'][k]['rows']];assert pages[0]['series'][k]['seriesId']==sid
            want=gw.post('/api/history/query',{'seriesIds':[sid],'fromMs':window['fromMs'],'toMs':window['toMs'],'resolution':'raw','maxVertices':4000})['series'][0]['buckets']
            assert len(got)==sum(b[col['count']] for b in want) and [r[0] for r in got]==sorted(r[0] for r in got),(sid,len(got))
            if sid==by['count']['id']:assert [r[1] for r in got]==sorted({r[1] for r in got}),'count values repeat or skip order'
        while len(pages)<3:pages.append(tool(action='query',seriesIds=[temp['id']],range='1m'))
        exhausted=tool('budget_exhausted',action='query',seriesIds=[temp['id']],range='1m');assert 'extended' in exhausted['error']
        tool('invalid',action='query',cursor='h1:bad',budget='extended')
        deep=tool(action='query',seriesIds=[temp['id']],range='10m',resolution='s10',limit=64,budget='extended')
        assert deep['series'][0]['resolution']=='s10' and deep['budget']['queriesLeft']==12-4 and len(deep['series'][0]['rows'])<=64,deep['budget']
        # Export creates a job for the user's download only; the CSV never enters the result.
        job=tool(action='export',seriesIds=[by['count']['id']],range='5m');assert job['id'] and 'Export' in job['note'] and 'rows' in job,job
        state=wait('tool export',lambda:(lambda j:j if j['state']!='running' else None)(tool(action='export',id=job['id'])))
        assert state['state']=='done' and state['rows']>0,state
        assert gw.request('/api/history/jobs/%s/cancel'%job['id'],{},200,setup=True)['deleted'] is True
        # The attached-history summary uses the same time zone.
        gw.post('/api/threads/history-thread/turns',dict(text='z',resources=[dict(ref,kind='history')],timeZone=dict(name='',offsetMinutes=-330)))
        zoned=json.loads(json.loads((home/'turn.json').read_text())['historyContext'].split('\n',1)[1])
        assert zoned['timeZone']=='UTC-05:30' and zoned['references'][0]['series'][0]['lastAt'].endswith('-05:30'),zoned
        print('PASS model history tool: discover, latest, exact summary, raw pages by cursor, per-turn budget, export, time zone',flush=True)

        # Flash wear (docs/91 §9.3): the disk's daily write rate, dated life estimates, and the
        # pre-EOL policy: 0x02 lengthens commits to 30 s, 0x03 keeps latest readings only.
        status=gw.get('/api/history/status');f=status['flash']
        assert f['available'] and f['disk']=='flash' and f['lifeTimeA']=='0x01' and f['preEol']=='0x01' and f['policy']=='normal',f
        assert [h['preEol'] for h in f['lifeHistory']]==['0x01'] and json.loads((history/'flash.json').read_text())['disk']=='flash',f
        assert status['walSyncs']>0 and status['walBytes']>=4<<20 and status['walUsedBytes']<status['walBytes'],status
        # History shares its file system: free space against the floor is reported, nothing removed here.
        sp=status['space'];assert sp['sizeBytes']>sp['freeBytes']>0 and sp['minFreePct']==10 and sp['evictedSegments']==0 and sp['lastEvictionMs'] is None,sp
        assert not status['paused'] and 'retentionDays' not in status,status
        # Nothing goes for age, only for space: per-level bytes and earliest record, and the summary shares.
        lv=status['levels'];assert set(lv)=={'raw','s10','m1','m10','h1','d1','quality'} and lv['raw']['bytes']==status['rawBytes'],lv
        assert sum(lv[k]['bytes'] for k in lv if k!='raw')==status['summaryBytes'] and lv['raw']['oldestMs']==status['rawOldestMs'],lv
        assert all(lv[k]['oldestMs'] is None or lv[k]['oldestMs']<=lv['raw']['oldestMs'] for k in ('s10','m1','m10','h1','d1')),lv
        assert status['sharePct']=={'m1':10,'m10':5,'top':2},status
        sectors(1000+2048)
        f=wait('flash rate',lambda:(lambda f:f if f.get('bytesPerDay') else None)(gw.get('/api/history/status')['flash']))
        assert f['bytesPerDay']>=1<<20 and f['writtenBytesSinceBoot']==3048*512 and f['windowHours']<24,f
        eol=lambda v:(flash/'device'/'pre_eol_info').write_text(v+'\n')
        eol('0x02');s=wait('longer commits',lambda:(lambda s:s if s['flash']['policy']=='longer-commits' else None)(gw.get('/api/history/status')))
        assert s['commitMs']==30000 and not s['latestOnly'] and [h['preEol'] for h in s['flash']['lifeHistory']]==['0x01','0x02'],s
        eol('0x03');s=wait('latest only',lambda:(lambda s:s if s['latestOnly'] else None)(gw.get('/api/history/status')))
        dropped,seen=s['droppedSamples'],gw.get('/api/history/datasets')['items'][0]['lastObservedMs']
        s=wait('readings kept as latest only',lambda:(lambda s:s if s['droppedSamples']>dropped+5 else None)(gw.get('/api/history/status')))
        assert gw.get('/api/history/datasets')['items'][0]['lastObservedMs']>seen and s['flash']['policy']=='latest-only',s
        eol('0x01');s=wait('normal again',lambda:(lambda s:s if s['flash']['policy']=='normal' else None)(gw.get('/api/history/status')))
        assert s['commitMs']==200 and not s['latestOnly'] and len(s['flash']['lifeHistory'])==4,s
        print('PASS flash wear: daily write rate, dated life estimates, pre-EOL policy',flush=True)

        # Contract errors carry codes the page can map to messages.
        assert gw.post('/api/history/query',{'seriesIds':ids,'fromMs':10,'toMs':10},400)['code']=='invalid'
        assert gw.post('/api/history/query',{'seriesIds':['0'*32],'fromMs':0,'toMs':10},404)['code']=='series_not_found'
        assert gw.post('/api/history/query',{'seriesIds':[ids[0]]*2,'fromMs':0,'toMs':10},400)['code']=='invalid'
        assert gw.post('/api/history/query',{'seriesIds':['a']*8,'fromMs':0,'toMs':10},400)['code']=='invalid'
        assert gw.post('/api/history/query',{'seriesIds':ids,'fromMs':0,'toMs':10,'resolution':'week'},400)['code']=='invalid'
        assert gw.post('/api/history/query',{'seriesIds':ids,'fromMs':0,'toMs':10,'viewportWidth':0},400)['code']=='invalid'
        assert gw.post('/api/history/latest',{'seriesIds':[]},400)['code']=='invalid'
        assert gw.get('/api/history/datasets/%s/series'%('0'*32),404)['code']=='dataset_not_found'
        assert gw.get('/api/history/datasets?limit=0',400) and gw.get('/api/history/datasets?limit=abc',400)
        assert gw.get('/api/history/elsewhere',404)
        status=gw.get('/api/history/status');assert status['queue']['droppedSamples']==0 and status['rejectedSamples']==0,status
        m=status['manage'];assert m['source']=='service' and m['quotaSource']=='service' and m['canChangeQuota'] and not m['canEnable'],m
        # The device's switch (docs/91 §8.1): a new device records nothing until switched on; the switch
        # applies without restarting acquisition, and off again stops new readings. Edits keep it.
        other=gw.action('instance.save',plugin=package['id'],name='2 号表',enabled=True,config=config);assert other['history'] is False,other
        reads=device.reads;wait('second meter polls',lambda:device.reads>=reads+10);time.sleep(.5)
        assert [d['sourceInstanceId'] for d in gw.get('/api/history/datasets')['items']]==[instance['id']]
        assert gw.action('instance.history',id=other['id'],enabled=True)['history'] is True
        second=wait('second dataset',lambda:next((d for d in gw.get('/api/history/datasets')['items'] if d['sourceInstanceId']==other['id']),None))
        temp2=next(s['id'] for s in gw.get('/api/history/datasets/%s/series'%second['id'])['items'] if s['key']=='temp')
        epoch=wait('second latest',lambda:gw.post('/api/history/latest',{'seriesIds':[temp2]})['items'][0]['lastObserved'])['epoch']
        assert gw.action('instance.history',id=other['id'],enabled=False)['history'] is False;time.sleep(.5)
        held=gw.post('/api/history/latest',{'seriesIds':[temp2]})['items'][0]['lastObserved']['seq'];time.sleep(1.5)
        assert gw.post('/api/history/latest',{'seriesIds':[temp2]})['items'][0]['lastObserved']['seq']==held
        edited=gw.action('instance.save',id=other['id'],plugin=package['id'],name='2 号表',enabled=True,config=config);assert edited['history'] is False,edited
        gw.action('instance.history',id=other['id'],enabled=True)
        back=wait('recording again',lambda:(lambda o:o if o['seq']>held else None)(gw.post('/api/history/latest',{'seriesIds':[temp2]})['items'][0]['lastObserved']))
        assert back['epoch']>epoch,(back,epoch)   # the edit above restarted the instance; the switch itself does not
        epoch=back['epoch'];gw.action('instance.history',id=other['id'],enabled=False);gw.action('instance.history',id=other['id'],enabled=True)
        again=wait('no restart',lambda:(lambda o:o if o['seq']>back['seq']+2 else None)(gw.post('/api/history/latest',{'seriesIds':[temp2]})['items'][0]['lastObserved']))
        assert again['epoch']==epoch,(again,epoch)
        assert gw.action('instance.history',expected=404,id='0'*32,enabled=True)
        assert gw.action('instance.history',expected=400,id=other['id'],enabled='yes')
        gw.action('instance.remove',id=other['id'])
        assert gw.request('/api/history/manage',{'action':'enable','quotaMb':512},409,setup=True)['code']=='enabled'
        gw.stop();print('PASS request validation and status counters; the device switch: new devices off, on and off without restart, kept by edits',flush=True)

        # Page enabling (docs/91 §10.1): no service directory; the page picks a quota that fits above the
        # partition's floor, with retention estimates at the running acquisition load; the gateway creates
        # <home>/store and records at once. The running meter instance from above starts again here.
        page=home/'page-home';gw=Gateway(home,None);gw.env['GW_HISTORY_HOME']=str(page);status=gw.start(args.fixture)
        m=status['manage'];assert status['state']=='disabled' and m['canEnable'] and m['source'] is None and not page.exists(),m
        assert m['minQuotaMb']==256 and m['maxQuotaMb']>=1024 and m['maxQuotaMb']%64==0 and m['suggestedQuotaMb'] in m['quotaOptionsMb'],m
        assert all(256<=q<=m['maxQuotaMb'] for q in m['quotaOptionsMb']) and m['quotaOptionsMb']==sorted(m['quotaOptionsMb']),m
        m=wait('acquisition load',lambda:(lambda m:m if m['load']['points']==2 and m['estimates'] else None)(gw.get('/api/history/status')['manage']))
        assert m['load']['sources']==1 and 4<=m['load']['samplesPerSecond']<=12,m['load']   # 2 points every 0.2 s
        est={e['quotaMb']:e for e in m['estimates']};assert set(est)==set(m['quotaOptionsMb']),m
        assert all(e['rawDays']>0 and e['m1Days']>=e['rawDays'] and e['h1Days']>=e['m10Days']>=e['m1Days'] for e in est.values()),est
        assert est[512]['rawDays']<est[1024]['rawDays'],est
        assert gw.request('/api/history/manage',{'action':'enable','quotaMb':512},403)['error']   # writes need the page header
        assert gw.request('/api/history/manage',{'action':'enable','quotaMb':100},400,setup=True)['code']=='invalid'
        assert gw.request('/api/history/manage',{'action':'enable','quotaMb':m['maxQuotaMb']+64},400,setup=True)['code']=='invalid'
        assert gw.request('/api/history/manage',{'action':'enable'},400,setup=True)['code']=='invalid'
        gw.request('/api/history/manage',{'action':'remove'},400,setup=True)
        assert gw.request('/api/history/manage',{'action':'quota','quotaMb':512},409,setup=True)['code']=='disabled'
        assert not page.exists()
        status=gw.request('/api/history/manage',{'action':'enable','quotaMb':512},200,setup=True)
        assert status['state']=='ready' and status['quotaBytes']==512<<20 and status['manage']['source']=='page' and status['manage']['quotaSource']=='page',status
        assert oct(page.stat().st_mode&0o777)=='0o700' and oct((page/'store').stat().st_mode&0o777)=='0o700'
        saved=json.loads((page/'store'/'manage.json').read_text());assert saved['quotaMb']==512 and saved['enabledAtMs']>0,saved
        assert gw.request('/api/history/manage',{'action':'enable','quotaMb':512},409,setup=True)['code']=='enabled'
        wait('page dataset',lambda:gw.get('/api/history/datasets')['total']==1)
        # One writer per store: a second process on the same directory is refused.
        other=home/'other';other.mkdir();second=Gateway(other,page/'store');s2=second.start(args.fixture)
        assert s2['state']=='unavailable' and 'another process' in s2['error'],s2;second.stop()
        gw.stop()
        # It comes back by itself; the page quota wins over a service value and a change is kept.
        gw=Gateway(home,None);gw.env.update(GW_HISTORY_HOME=str(page),GW_HISTORY_QUOTA_MB='300');status=gw.start(args.fixture)
        assert status['state']=='ready' and status['manage']['source']=='page' and status['quotaBytes']==512<<20,status
        assert gw.request('/api/history/manage',{'action':'quota','quotaMb':100},400,setup=True)['code']=='invalid'
        status=gw.request('/api/history/manage',{'action':'quota','quotaMb':1024},200,setup=True)
        assert status['quotaBytes']==1024<<20 and 1024 in status['manage']['quotaOptionsMb'],status
        assert json.loads((page/'store'/'manage.json').read_text())=={'quotaMb':1024,'enabledAtMs':saved['enabledAtMs']}
        # Stop recording: nothing new is stored, what is stored stays readable; it survives a restart.
        assert status['recording'] and status['manage']['canStop'] and not status['manage']['canResume'],status
        assert gw.request('/api/history/manage',{'action':'resume'},409,setup=True)['code']=='recording'
        status=gw.request('/api/history/manage',{'action':'stop'},200,setup=True)
        assert not status['recording'] and status['manage']['canResume'] and status['state']=='ready',status
        assert json.loads((page/'store'/'manage.json').read_text())['recording'] is False
        assert gw.request('/api/history/manage',{'action':'stop'},409,setup=True)['code']=='stopped'
        d=gw.get('/api/history/datasets')['items'][0];held=d['lastObservedMs'];count=gw.get('/api/history/status')['appendedSamples']
        time.sleep(1.5);status=gw.get('/api/history/status');assert status['appendedSamples']==count and gw.get('/api/history/datasets')['items'][0]['lastObservedMs']==held,status
        assert status['manage']['load']['points']==2,status['manage']   # the load is still seen for estimates
        gw.stop();gw=Gateway(home,None);gw.env['GW_HISTORY_HOME']=str(page);status=gw.start(args.fixture)
        assert status['state']=='ready' and not status['recording'],status
        time.sleep(1);assert gw.get('/api/history/status')['appendedSamples']==0
        status=gw.request('/api/history/manage',{'action':'resume'},200,setup=True);assert status['recording'],status
        assert 'recording' not in json.loads((page/'store'/'manage.json').read_text())
        wait('recording again',lambda:gw.get('/api/history/datasets')['items'][0]['lastObservedMs']>held)
        # Deleting one device's history removes its files and exports; the device, still acquiring,
        # starts a new history at its next reading.
        old=gw.get('/api/history/datasets')['items'][0];sids=[s['id'] for s in gw.get('/api/history/datasets/%s/series'%old['id'])['items']]
        job=gw.request('/api/history/exports',{'datasetId':old['id'],'seriesIds':sids,'fromMs':0,'toMs':int(time.time()*1000)},200,setup=True)
        wait('export',lambda:gw.get('/api/history/jobs/%s'%job['id'])['state']=='done')
        assert (page/'store'/'datasets'/old['id']).is_dir() and any((page/'store'/'exports').iterdir())
        assert gw.request('/api/history/manage',{'action':'delete','datasetId':'0'*32},404,setup=True)['code']=='dataset_not_found'
        assert gw.request('/api/history/manage',{'action':'delete'},404,setup=True)['code']=='dataset_not_found'
        assert gw.request('/api/history/manage',{'action':'delete','datasetId':old['id']},200,setup=True)=={'deleted':old['id']}
        assert not (page/'store'/'datasets'/old['id']).exists() and not any((page/'store'/'datasets').glob('*.deleted'))
        assert not any((page/'store'/'exports').iterdir()) and gw.get('/api/history/jobs/%s'%job['id'],404)
        assert gw.get('/api/history/datasets/%s/series'%old['id'],404)['code']=='dataset_not_found'
        fresh=wait('new history',lambda:(lambda l:l['items'][0] if l['total']==1 and l['items'][0]['id']!=old['id'] else None)(gw.get('/api/history/datasets')))
        assert fresh['sourceInstanceId']==old['sourceInstanceId'] and fresh['seriesCount']==2,fresh
        gw.stop()
        # The same store named by the service: the page's quota is kept with the store.
        gw=Gateway(home,page/'store');status=gw.start(args.fixture)
        assert status['manage']['source']=='service' and status['manage']['quotaSource']=='page' and status['quotaBytes']==1024<<20,status
        gw.stop();print('PASS page enabling: quota choices with estimates, header and range checks, created 0700, kept across restarts, one writer per store; stop and resume survive a restart; deleting a device history removes its files and exports',flush=True)
    device.close()

if __name__=='__main__':main()
