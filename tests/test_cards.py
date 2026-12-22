"""Conversation card contract and actual loopback write/serve lifecycle.

Only a private HTTP fixture, private HOME, loopback TCP and installed test
packages are used. No field addresses, system config or real user threads.
"""
import argparse,contextlib,copy,json,os,signal,socket,struct,subprocess,tempfile,time
import urllib.error,urllib.request
from pathlib import Path
from unittest.mock import patch
from test_plugin_creation import Api,port
from test_plugin_lifecycle import create_registry_cli
from test_plugin_modbus_write import Device,point
from test_plugin_modbus_server import Client,config as server_config

ROOT=Path(__file__).resolve().parents[1]
THREAD='card-fixture'


def main():
    parser=argparse.ArgumentParser();parser.add_argument('--fixture',type=Path,default=ROOT/'tests/httpd_fixture');args=parser.parse_args();fixture=args.fixture.resolve()
    checks=[]
    def passed(name):checks.append(name);print('PASS '+name,flush=True)
    with contextlib.ExitStack() as stack:
        old=os.environ.get('GW_TEST_CARD_THREAD');os.environ['GW_TEST_CARD_THREAD']=THREAD
        old_turn=os.environ.get('GW_TEST_CARD_TURN_ID');os.environ['GW_TEST_CARD_TURN_ID']='019a-fixture-turn'   # Codex's id of the running turn
        def restore():
            if old is None:os.environ.pop('GW_TEST_CARD_THREAD',None)
            else:os.environ['GW_TEST_CARD_THREAD']=old
            if old_turn is None:os.environ.pop('GW_TEST_CARD_TURN_ID',None)
            else:os.environ['GW_TEST_CARD_TURN_ID']=old_turn
        stack.callback(restore)
        device=Device();stack.callback(device.close)
        home=Path(stack.enter_context(tempfile.TemporaryDirectory(prefix='gw-cards-',dir=ROOT/'.build')))
        stack.enter_context(patch.dict(os.environ,GW_CODEX_BIN=create_registry_cli(home)))
        api=Api(ROOT,home,{},fixture=fixture);stack.callback(api.close)
        def http(path,body=None,expected=200,method=None,auth=True,setup=True):
            headers={'Content-Type':'application/json'}
            if auth:headers['X-GW-Token']='isolated-creation-test'
            if setup:headers['X-GW-Setup']='1'
            req=urllib.request.Request('http://127.0.0.1:%d%s'%(api.port,path),data=json.dumps(body).encode() if body is not None else None,headers=headers,method=method)
            try:
                with urllib.request.urlopen(req,timeout=30) as r:code,data=r.status,json.load(r)
            except urllib.error.HTTPError as e:code,data=e.code,json.load(e)
            assert code in (expected if isinstance(expected,tuple) else (expected,)),(path,code,data);return data
        def mcp(action,tool='gateway_cards',error=False,**fields):
            result=http('/api/plugins/mcp',dict(jsonrpc='2.0',id=1,method='tools/call',params=dict(name=tool,arguments=dict(action=action,**fields))))['result']
            data=json.loads(result['content'][0]['text']);assert result['isError']==error,(action,data);return data
        def publish(key,blocks,**fields):return mcp('publish',key=key,card=dict(schemaVersion=1,title='Live card <script>alert(1)</script>',blocks=blocks),**fields)
        def get(card):return api.action('card.get',threadId=THREAD,id=card['id'])
        def sampled(card,value):
            end=time.monotonic()+5
            while True:
                current=get(card)
                if current['points'][0].get('value')==value:return current
                assert time.monotonic()<end,current;time.sleep(.025)
        def fresh(previous_generation=None):
            reads=device.reads;end=time.monotonic()+8
            while True:
                state=api.status(source)
                runtime=next((r for r in api.action('list')['runtime'] if r['id']==source['id']),{})
                if device.reads>=reads+2 and state.get('ok') and runtime.get('phase')=='running' and runtime.get('runtimeGeneration')!=previous_generation:return runtime['runtimeGeneration']
                assert time.monotonic()<end,state;time.sleep(.025)
        def review(card,value=23):return api.action('card.review',threadId=THREAD,id=card['id'],revision=card['revision'],blockId='write',values=[dict(key='setpoint',value=value)])
        def execute(card,check,id,**kw):
            body=dict(threadId=THREAD,id=card['id'],revision=card['revision'],nonce=check['nonce'],requestId=id,confirm=True);body.update(kw)
            return api.action('card.execute',**body)
        def settled(card,state):
            end=time.monotonic()+8
            while time.monotonic()<end:
                result=get(card)
                if result['operations'] and result['operations'][-1]['delivery']==state:return result
                time.sleep(.025)
            raise AssertionError(('unexpected delivery',state,result))
        tools=http('/api/plugins/mcp',dict(jsonrpc='2.0',id=1,method='tools/list'))['result']['tools']
        assert {t['name'] for t in tools}=={'gateway_plugins','gateway_lanbridge','gateway_cards','gateway_history'}
        assert mcp('context')['threadId']==THREAD
        cli=subprocess.run([str(ROOT/'gw-agent'),'--plugin','cards',json.dumps(dict(action='context'))],env=api.env,capture_output=True,text=True,timeout=10)
        assert cli.returncode==0 and json.loads(cli.stdout)['threadId']==THREAD
        forbidden=subprocess.run([str(ROOT/'gw-agent'),'--plugin','cards',json.dumps(dict(action='execute',threadId='other'))],env=api.env,capture_output=True,text=True,timeout=10)
        assert forbidden.returncode!=0 and 'error' in json.loads(forbidden.stdout)
        mcp('publish',threadId='another-thread',key='forbidden',card={},error=True)
        mcp('execute',error=True);mcp('card.list',tool='gateway_plugins',error=True)
        http('/api/plugins',dict(action='card.list',threadId=THREAD),expected=401,auth=False)
        http('/api/plugins',dict(action='card.list',threadId=THREAD),expected=403,setup=False)
        passed('same authenticated MCP discovers cards; agent context is bound and execution/cross-thread overrides are rejected')

        rows=[dict(id='row%d'%i,values=dict(name='n'*166)) for i in range(64)]
        editor=dict(type='editor',id='table',columns=[dict(id='name',label='Summary',type='text')],rows=rows)
        assert '12 KiB' in publish('large',[editor],error=True)['error']
        assert not api.action('card.manage')['cards']
        passed('oversized default values are rejected before a card can prevent the next reload')

        cfg=device.config();points=[point('setpoint'),dict(point('readonly',4),writable=False),point('switch',5,type='bool',function=1)]
        draft=api.create('modbus-tcp',dict(name='Card test device',points=points),cfg);source=api.save(draft,cfg)
        api.action('instance.start',id=source['id']);api.wait(source,lambda d:d.get('ok') and d['channels'][0]['value']==11)
        ref=dict(instanceId=source['id'],key='setpoint');blocks=[dict(type='metrics',id='read',points=[ref]),dict(type='trend',id='trend',points=[ref],maxAgeMs=1000)]
        card=publish('readings',blocks);same=publish('readings',blocks)
        assert card['id']==same['id'] and same['revision']==card['revision'],(card,same)
        assert card['turnId']=='019a-fixture-turn',card   # the page places the card under this turn's reply
        sampled(card,11)
        for bad in [dict(type='html',id='bad',html='<img onerror=alert(1)>'),dict(type='text',id='bad',text='x',action='instance.start'),dict(type='trend',id='bad',points=[dict(instanceId='missing',key='fake')]),dict(type='write',id='bad',instanceId=source['id'],points=[dict(key='readonly',value=1)])]:
            publish('invalid',[bad],error=True)
        mcp('get',id=card['id'],threadId='other',error=True)
        api.action('card.get',id=card['id'],threadId='other',expected=404)
        changed=publish('readings',blocks+[dict(type='text',id='note',text='Actual sample only')],id=card['id'],revision=card['revision'])
        assert changed['revision']==card['revision']+1
        publish('readings',blocks,id=card['id'],revision=card['revision'],error=True);card=changed
        passed('publication validates real references, read-only permissions and inert component whitelist; same-turn retries and revision checks work')

        time.sleep(1.1);sample=get(card);assert len(sample['points'][0]['history'])>=2
        device.registers[:2]=struct.pack('>H',17);api.wait(source,lambda d:d.get('ok') and d['channels'][0]['value']==17)
        sample=sampled(card,17);assert sample['points'][0]['history'][-1][1]==17
        history=http('/api/threads/'+THREAD+'/items');assert history['cards'][0]['id']==card['id'] and history['cards'][0]['turnId']=='019a-fixture-turn'
        assert 'cards' not in http('/api/threads/empty-card-thread/items')
        assert not device.writes
        passed('live metrics and trend samples use actual collector values; history restores cards without device writes')

        mapping=dict(key='setpoint',name='Setpoint',unit='',area='holding',address=0,type='uint16',byteOrder='AB',writable=False,source='instance',sourceInstance=source['id'],sourceKey='setpoint',maxAgeMs=5000)
        service_cfg=server_config();service_cfg['mappings']=[mapping]
        service=mcp('prepare_service',key='service',goal='Expose collected setpoint',protocol='modbus-tcp-server',definition=dict(name='Card test service'),config=service_cfg)
        task_id=service['spec']['blocks'][0]['taskId'];task=api.action('task.get',id=task_id)
        assert task['threadId']==THREAD and task['setup']['ready'] and task['setup']['config']['mappings']==[mapping]
        assert mcp('prepare_service',key='service',goal='Expose collected setpoint',protocol='modbus-tcp-server',definition=dict(name='Card test service'),config=service_cfg)['id']==service['id']
        with socket.socket() as free:free.bind(('127.0.0.1',service_cfg['port']))
        result=api.action('task.activate',id=task_id,revision=task['setup']['revision'],config=task['setup']['config'],start=True)
        api.packages.append(result['plugin']);server_id=result['setup']['instanceId'];api.instances.append(server_id)
        server=next(i for i in api.action('list')['instances'] if i['id']==server_id);api.wait(server,lambda d:d.get('state')=='listening')
        client=Client(service_cfg['port'])
        try:client.call(bytes.fromhex('0300000001'),b'\x03\x02'+struct.pack('>H',17))
        finally:client.close()
        passed('service tool binds an idempotent draft to the conversation; listener opens only after real confirmation and serves real mapped data')

        write=publish('write',[dict(type='write',id='write',instanceId=source['id'],points=[dict(key='setpoint',value=23)])])
        check=review(write);assert not device.writes and check['card']['points'][0]['value']==17
        inventory=api.action('card.manage')
        item=next(c for c in inventory['cards'] if c['id']==write['id'])
        assert item['busy'] and set(item)=={'id','threadId','title','createdAt','revision','stateVersion','receipts','busy'}
        api.action('card.remove',cards=[item],confirm=True,expected=409)
        http('/api/plugins',dict(action='card.manage'),expected=401,auth=False)
        http('/api/plugins',dict(action='card.remove',cards=[item],confirm=True),expected=403,setup=False)
        mcp('manage',error=True);mcp('remove',cards=[item],confirm=True,error=True)
        assert not device.writes
        passed('cleanup is browser-only, returns metadata and protects a live confirmation')
        def cancel(nonce):
            api.action('card.cancel_review',threadId=THREAD,id=write['id'],revision=write['revision'],nonce=nonce)
        previous=check;check=review(write)
        cancel(previous['nonce'])
        api.action('card.remove',cards=[item],confirm=True,expected=409)
        cancel(check['nonce'])
        assert not next(c for c in api.action('card.manage')['cards'] if c['id']==write['id'])['busy']
        execute(write,check,'cancelled',expected=409)
        assert not device.writes
        check=review(write)
        passed('cancelling a review releases only its own confirmation and never writes the device')
        assert 'nonce' not in json.dumps(get(write)) and 'runtimeGeneration' not in json.dumps(mcp('get',id=write['id']))
        execute(write,check,'request-1',confirm=False,expected=400)
        execute(write,dict(nonce='bad'),'request-1',expected=409)
        queued=execute(write,check,'request-1');assert queued['operations'][0]['delivery']=='queued'
        for _ in range(5):
            current=get(write);assert current['operations'][0]['delivery'] in ('queued','pending_response','acknowledged')
        ack=settled(write,'acknowledged');assert ack['operations'][0]['values']==[dict(key='setpoint',value=23)]
        execute(write,check,'request-1');execute(write,check,'another-id',expected=409)
        api.wait(source,lambda d:d.get('ok') and d['channels'][0]['value']==23);assert len(device.writes)==1
        persisted=json.loads((home/'gateway/conversation-cards/cards.json').read_text());assert next(c for c in persisted['cards'] if c['id']==write['id'])['operations'][0]['delivery']=='acknowledged'
        passed('review sends nothing; explicit execution persists one request, correlates actual ACK/readback and rejects duplicate nonce or missing confirmation')

        device.mode='reject';check=review(write,24);execute(write,check,'request-reject');rejected=settled(write,'rejected');assert rejected['operations'][-1]['exceptionCode']==2
        fresh();device.mode='drop';check=review(write,25);execute(write,check,'request-drop');settled(write,'uncertain');assert len(device.writes)==3
        time.sleep(.5);assert len(device.writes)==3
        passed('device exception and missing reply produce rejected/uncertain receipts without automatic retries')

        generation=fresh();check=review(write,26);api.action('instance.stop',id=source['id']);api.action('instance.start',id=source['id']);api.wait(source,lambda d:d.get('ok'))
        guarded=http('/api/plugins',dict(action='card.execute',threadId=THREAD,id=write['id'],revision=write['revision'],nonce=check['nonce'],requestId='stale-generation',confirm=True),expected=(200,409))
        # A stale cached snapshot can pass the browser-side stage, but the
        # command owner must reject that generation before any device I/O.
        if 'operations' in guarded:assert guarded['operations'][-1]['delivery']=='not_sent'
        assert len(device.writes)==3
        generation=fresh(generation)
        stopped=api.action('instance.stop',id=source['id']);stale=get(card);assert stale['points'][0]['value'] is None and stale['points'][0]['hasValue'] is False and stale['points'][0]['history'][-1][1] is None
        api.action('instance.start',id=source['id']);fresh(generation)
        passed('same-ID source restart invalidates reviews and stopped sources become null gaps rather than false zeroes')

        check=review(write,27);device.mode='delay';import threading;device.write_gate=threading.Event()
        execute(write,check,'restart-pending')
        end=time.monotonic()+3
        while len(device.writes)<4:assert time.monotonic()<end;time.sleep(.01)
        api.process.send_signal(signal.SIGTERM);api.process.wait(25);device.write_gate.set()
        api.process=subprocess.Popen([str(fixture),str(api.port)],env=api.env,stdout=subprocess.DEVNULL,stderr=api.errors)
        end=time.monotonic()+10
        while True:
            try:restored=get(write);break
            except OSError:assert time.monotonic()<end;time.sleep(.025)
        assert restored['operations'][-1]['delivery']=='uncertain' and restored['operations'][0]['delivery']=='acknowledged'
        assert len(get(card)['points'][0]['history'])>=2
        time.sleep(.5);assert len(device.writes)==4
        execute(write,check,'restart-pending');assert len(device.writes)==4
        passed('gateway restart retains cards/trends and completed receipts, marks inflight writes uncertain and never replays them')

        fresh();coil=publish('coil',[dict(type='write',id='write',instanceId=source['id'],points=[dict(key='switch',value=True)])])
        checked=api.action('card.review',threadId=THREAD,id=coil['id'],revision=coil['revision'],blockId='write',values=[dict(key='switch',value=True)])
        execute(coil,checked,'coil-true');done=settled(coil,'acknowledged');assert done['operations'][0]['values'][0]['value'] is True and device.coils[5]==1 and len(device.writes)==5
        passed('boolean proposals retain their reviewed type and execute one real FC05 coil write through numeric native command validation')

        # Reconfiguration with the same instance ID must not silently reuse a binding.
        api.action('instance.save',id=source['id'],plugin=source['plugin'],name=source['name'],enabled=False,config={**cfg,'pollInterval':.2})
        invalid=get(card)['points'][0];assert not invalid['available'] and invalid['value'] is None
        api.action('card.review',threadId=THREAD,id=write['id'],revision=write['revision'],blockId='write',values=[dict(key='setpoint',value=28)],expected=409)
        for n in range(12):publish('limit-'+str(n),[dict(type='text',id='text',text='bounded')])
        publish('over-limit',[dict(type='text',id='text',text='bounded')],error=True)
        passed('source configuration fingerprints prevent rebinding; per-conversation card quota fails visibly')
        page=api.action('card.manage')
        assert page['limit']==64 and len(page['cards'])==16
        chosen=page['cards'][-3::2]
        def remove(items,expected,confirm=True):
            return api.action('card.remove',cards=items,confirm=confirm,expected=expected)
        remove(chosen,400,False);remove([],400)
        for stale in [dict(threadId='other'),dict(revision=99),dict(stateVersion=99),dict(receipts=99),dict(id='missing')]:
            remove([chosen[0],dict(chosen[1],**stale)],409)
        remove([chosen[0],chosen[0]],409)
        assert api.action('card.manage')==page
        # A directory in place of the file makes atomic rename fail even as root.
        path=home/'gateway/conversation-cards/cards.json'
        backup=path.with_suffix('.original')
        path.rename(backup);path.mkdir()
        try:
            remove(chosen,503)
            assert api.action('card.manage')==page
        finally:
            path.rmdir();backup.rename(path)
        keep=[c['id'] for c in page['cards'] if c not in chosen]
        assert [c['id'] for c in remove(chosen,200)['cards']]==keep
        assert [c['id'] for c in json.loads(path.read_bytes())['cards']]==keep
        remove(chosen,409)
        assert len(api.action('list')['instances'])==2 and api.action('task.get',id=task_id)
        publish('after-cleanup',[dict(type='text',id='text',text='slot available')])
        passed('confirmed batch removal rejects stale selections, rolls back on disk failure and frees quota without deleting devices or tasks')
        http('/api/threads/'+THREAD+'/delete',body=dict(confirm=True),expected=200)
        assert api.action('card.list',threadId=THREAD)['cards']==[]
        api.action('task.get',id=task_id,expected=404)
        assert len(api.action('list')['instances'])==2
        passed('deleting the conversation clears its cards and setup state while the saved instances remain available')

        static=publish('unchanged',[dict(type='text',id='text',text='no samples')])
        original=path.stat()
        time.sleep(5.1)
        get(static);api.action('card.list',threadId=THREAD)
        assert (path.stat().st_ino,path.stat().st_mtime_ns)==(original.st_ino,original.st_mtime_ns)
        passed('reading a static card after the sample flush interval does not rewrite the file')

        # A previous release allowed a spec whose defaults exceeded the input budget.
        saved=json.loads(path.read_bytes())['cards'][0]
        legacy=copy.deepcopy(saved);legacy.update(id='legacy',key='legacy',inputs={'table':rows})
        legacy['spec']['blocks']=[editor]
        other=Path(stack.enter_context(tempfile.TemporaryDirectory(prefix='gw-cards-old-',dir=ROOT/'.build')))
        file=other/'gateway/conversation-cards/cards.json'
        file.mkdir(parents=True)
        reopened=Api(ROOT,other,{},fixture=fixture);stack.callback(reopened.close)
        reopened.action('card.manage',expected=503)
        file.rmdir()
        file.write_text(json.dumps(dict(version=1,cards=[saved,legacy])))
        assert len(reopened.action('card.manage')['cards'])==2
        assert reopened.action('card.get',threadId=THREAD,id=legacy['id'])['inputs']==legacy['inputs']
        passed('a transient read failure is retryable and old large defaults remain readable')
    print('PASS %d conversation-card integration groups'%len(checks),flush=True)


if __name__=='__main__':main()
