"""Generic card inputs/workflows/actions against real isolated HTTP and runtime.

All device traffic stays on a private loopback Modbus simulator. Feedback uses
the deterministic connector fixture, never a real conversation or field device.
"""
import argparse,contextlib,copy,json,os,signal,subprocess,tempfile,time,urllib.error,urllib.request
from pathlib import Path
from unittest.mock import patch
from test_plugin_creation import Api
from test_plugin_lifecycle import create_registry_cli
from test_plugin_modbus_write import Device,point

ROOT=Path(__file__).resolve().parents[1]
THREAD='card-controls-fixture'

def main():
    parser=argparse.ArgumentParser();parser.add_argument('--fixture',type=Path,default=ROOT/'tests/httpd_fixture');args=parser.parse_args()
    with contextlib.ExitStack() as stack:
        home=Path(stack.enter_context(tempfile.TemporaryDirectory(prefix='gw-controls-',dir=ROOT/'.build')));log=home/'turn.json'
        stack.enter_context(patch.dict(os.environ,GW_CODEX_BIN=create_registry_cli(home)))
        stale_flag=home/'force-stale-snapshot'
        turn_result=home/'turn-result'
        for key,value in dict(GW_TEST_CARD_THREAD=THREAD,GW_TEST_CARD_TURN_LOG=str(log),GW_TEST_CARD_TURN_RESULT=str(turn_result),GW_TEST_SNAPSHOT_FLAG=str(stale_flag)).items():
            previous=os.environ.get(key);os.environ[key]=value
            stack.callback(lambda k=key,v=previous:os.environ.pop(k,None) if v is None else os.environ.__setitem__(k,v))
        device=Device();stack.callback(device.close);api=Api(ROOT,home,{},fixture=args.fixture.resolve());stack.callback(api.close)
        def http(path,body=None,expected=200):
            req=urllib.request.Request('http://127.0.0.1:%d%s'%(api.port,path),data=json.dumps(body).encode() if body is not None else None,headers={'Content-Type':'application/json','X-GW-Token':'isolated-creation-test','X-GW-Setup':'1'})
            try:
                with urllib.request.urlopen(req,timeout=30) as response:status,data=response.status,json.load(response)
            except urllib.error.HTTPError as e:status,data=e.code,json.load(e)
            assert status==expected,(path,status,data);return data
        def mcp(action,error=False,**fields):
            result=http('/api/plugins/mcp',dict(jsonrpc='2.0',id=1,method='tools/call',params=dict(name='gateway_cards',arguments=dict(action=action,**fields))))['result'];data=json.loads(result['content'][0]['text']);assert result['isError']==error,(action,data);return data
        def publish(key,blocks,steps=None,error=False,**kw):
            spec=dict(schemaVersion=1,title='Generic setup',blocks=blocks)
            if steps is not None:spec['steps']=steps
            return mcp('publish',error=error,key=key,card=spec,**kw)
        def get(card):return api.action('card.get',threadId=THREAD,id=card['id'])
        def action(card,name,expected=200,**kw):
            body=dict(threadId=THREAD,id=card['id'],revision=card['revision'],stateVersion=card['stateVersion']);body.update(kw);return api.action('card.'+name,expected=expected,**body)
        def settled(card,status):
            deadline=time.monotonic()+7
            while time.monotonic()<deadline:
                current=get(card)
                if current['events'][-1]['status']==status:return current
                time.sleep(.025)
            raise AssertionError(current)
        cfg=device.config();source=api.save(api.create('modbus-tcp',dict(name='Generic card source',points=[point('setpoint'),dict(point('readonly',4),writable=False)]),cfg),cfg)
        api.action('instance.start',id=source['id']);api.wait(source,lambda d:d.get('ok'))
        fields=[dict(id='name',label='Name',type='text',required=True,value='Prefilled meter'),dict(id='enabled',label='Additional option',type='switch',required=True,value=False),dict(id='detail',label='Details',type='textarea',required=True,visibleWhen=dict(field='enabled',equals=True)),dict(id='interval',label='Interval',type='number',required=True,min=1,max=60,step=1,value=5),dict(id='date',label='Date',type='date',value='2028-02-29'),dict(id='time',label='Time',type='datetime',value='2026-10-30T12:30'),dict(id='mode',label='Mode',type='select',value='normal',options=[dict(value='normal',label='Normal'),dict(value='fast',label='Fast')]),dict(id='tags',label='Tags',type='multiselect',value=['one'],options=[dict(value='one',label='One'),dict(value='two',label='Two')]),dict(id='source',label='Source',type='select',optionsFrom='instances',value=source['id']),dict(id='point',label='Point',type='select',optionsFrom='points',sourceField='source',value='setpoint')]
        form=dict(id='connection',type='form',fields=fields);buttons=dict(id='submit',type='actions',items=[dict(id='continue',label='Submit to assistant',kind='submit')])
        card=publish('form',[form,buttons]);assert card['inputs']['connection']['enabled'] is False and card['inputs']['connection']['interval']==5
        options=action(card,'options',blockId='connection',fieldId='source')['options'];assert any(o['value']==source['id'] for o in options)
        points=action(card,'options',blockId='connection',fieldId='point',instanceId=source['id'])['options'];assert {o['value'] for o in points}=={'setpoint','readonly'}
        for name in ('input','submit','options','feedback','action_review','action_execute'):mcp(name,error=True)
        bad_fields=[dict(id='password',label='Secret',type='text'),dict(id='bad',label='Script',type='html'),dict(id='date',label='Invalid date',type='date',value='2026-02-29'),dict(id='number',label='Invalid number',type='number',value=5,min=8),dict(id='same',label='One',type='text'),dict(id='same',label='Two',type='text')]
        for bad in bad_fields[:4]:publish('bad',[dict(id='form',type='form',fields=[bad])],error=True)
        publish('duplicate',[dict(id='form',type='form',fields=bad_fields[4:])],error=True)
        publish('arbitrary',[dict(id='action',type='actions',items=[dict(id='send',label='Arbitrary API',kind='fetch',url='/api/danger')])],error=True)
        print('PASS typed fields, defaults, real source/point choices and inert registered actions; model cannot submit or execute',flush=True)

        values=copy.deepcopy(card['inputs']);values['connection']['detail']='hidden stale value'
        saved=action(card,'input',mode='save',values=values);assert 'detail' not in saved['inputs']['connection'] and saved['stateVersion']==1
        action(card,'input',expected=409,mode='save',values=values);card=saved;values=copy.deepcopy(card['inputs'])
        for key,value in [('name',''),('interval',0),('interval',1.5),('mode','invented'),('date','2026-02-29'),('time','2026-10-30T25:30'),('tags',['one','one']),('point','missing'),('unknown','value')]:
            bad=copy.deepcopy(values);bad['connection'][key]=value;action(card,'submit',expected=400,blockId='submit',actionId='continue',requestId='invalid-'+key,values=bad)
        bad=copy.deepcopy(values);bad['connection']['enabled']=True;action(card,'submit',expected=400,blockId='submit',actionId='continue',requestId='conditional',values=bad)
        submitted=action(card,'submit',blockId='submit',actionId='continue',requestId='form-submit',values=values,locale='en');card=submitted['card'];assert card['events'][-1]['values']['connection']['enabled'] is False
        repeated=action(card,'submit',blockId='submit',actionId='continue',requestId='form-submit',values=values);assert len(repeated['card']['events'])==1
        different=copy.deepcopy(values);different['connection']['name']='different';action(card,'submit',expected=409,blockId='submit',actionId='continue',requestId='form-submit',values=different)
        assert not device.writes
        print('PASS required/conditional values, numeric ranges/steps, dates, selections, hidden-value pruning and input revision conflicts',flush=True)

        preview=action(card,'feedback',requestId='form-submit');assert 'Prefilled meter' in preview['message'] and 'form-submit' in preview['message'] and preview['message'].startswith('I submitted')
        reference=dict(id=card['id'],requestId='form-submit')
        http('/api/threads/other-thread/turns',dict(text='forged',cardEvent=reference),expected=404)
        turn_path='/api/threads/'+THREAD+'/turns'
        turn_result.write_text('r')
        rejected=http(turn_path,dict(text='forged message',cardEvent=reference),expected=502)
        assert rejected['turnRejected'] and rejected['error']=='resume rejected'
        restored=get(card)['events'][-1]
        assert restored['feedbackState']=='ready' and 'feedbackAt' not in restored
        assert restored['values']==card['events'][-1]['values']
        turn_result.unlink()
        http('/api/threads/'+THREAD+'/turns',dict(text='forged message',cardEvent=reference));turn=json.loads(log.read_text());assert turn['text']==preview['message'] and turn['threadId']==THREAD
        http('/api/threads/'+THREAD+'/turns',dict(text='again',cardEvent=reference),expected=409)
        assert get(card)['events'][-1]['feedbackState']=='requested'
        print('PASS authoritative submitted values continue the same conversation exactly once; forged text/cross-thread/replayed feedback rejected',flush=True)

        uncertain=publish('uncertain-feedback',[buttons])
        submitted=action(uncertain,'submit',blockId='submit',actionId='continue',requestId='uncertain-submit',values={})
        uncertain=submitted['card']
        turn_result.write_text('a')
        claim=dict(text=submitted['message'],cardEvent=dict(id=uncertain['id'],requestId='uncertain-submit'))
        ambiguous=http(turn_path,claim,expected=504)
        turn_result.unlink()
        assert not ambiguous.get('turnRejected') and get(uncertain)['events'][-1]['feedbackState']=='requested'
        http(turn_path,claim,expected=409)
        print('PASS rejected feedback can retry from the saved event; an ambiguous response stays claimed',flush=True)

        columns=[dict(id='key',label='Point',type='text',required=True),dict(id='address',label='Address',type='number',min=0,max=65535,step=1,required=True),dict(id='write',label='Writable',type='switch',value=False)]
        editor=dict(id='mapping',type='editor',columns=columns,rows=[dict(id='r1',values=dict(key='setpoint',address=0)),dict(id='r2',values=dict(key='readonly',address=2))],allowAdd=True,allowRemove=True)
        table=publish('editor',[editor,dict(buttons,items=[dict(id='save',label='Save mappings',kind='submit',**{'continue':False})])])
        rows=copy.deepcopy(table['inputs']['mapping']);rows[0]['values']['address']=10;rows[1]['selected']=False;rows.append(dict(id='r3',selected=True,values=dict(key='added',address=12,write=False)))
        result=action(table,'submit',blockId='submit',actionId='save',requestId='table-save',values=dict(mapping=rows));table=result['card'];assert table['inputs']['mapping'][1]['selected'] is False and len(table['inputs']['mapping'])==3 and 'message' not in result
        bad=copy.deepcopy(rows);bad[2]['values']['address']=-1;action(table,'submit',expected=400,blockId='submit',actionId='save',requestId='invalid-table',values=dict(mapping=bad))
        fixed=publish('fixed-editor',[dict(editor,allowAdd=False,allowRemove=False),buttons]);action(fixed,'input',expected=400,mode='save',values=dict(mapping=rows));action(fixed,'input',expected=400,mode='save',values=dict(mapping=[]))
        print('PASS table row editing/selection/addition/removal, typed cell validation and fixed-row constraints',flush=True)

        step_form=dict(id='connection',type='form',fields=[dict(id='name',label='Name',type='text',required=True)])
        steps=[dict(id='source',title='Connection',blocks=['connection']),dict(id='mapping',title='Mappings',blocks=['mapping']),dict(id='confirm',title='Confirm',blocks=['submit'])]
        wizard=publish('wizard',[step_form,editor,buttons],steps=steps)
        action(wizard,'submit',expected=403,blockId='submit',actionId='continue',requestId='skip',values={})
        action(wizard,'input',expected=400,mode='next',values={})
        wizard=action(wizard,'input',mode='next',values=dict(connection=dict(name='Wizard source')));assert wizard['stepIndex']==1
        wizard=action(wizard,'input',mode='back',values=dict(mapping=rows));assert wizard['stepIndex']==0 and len(wizard['inputs']['mapping'])==3
        wizard=action(wizard,'input',mode='next',values={});wizard=action(wizard,'input',mode='next',values={});assert wizard['stepIndex']==2
        done=action(wizard,'submit',blockId='submit',actionId='continue',requestId='wizard-submit',values={})['card'];assert done['complete'] and done['events'][-1]['values']['connection']['name']=='Wizard source'
        history=http('/api/threads/'+THREAD+'/items');restored=next(c for c in history['cards'] if c['id']==done['id']);assert restored['stepIndex']==2 and restored['complete']
        print('PASS multi-step gating, per-step validation, previous-step editing, saved table state and historical flow restoration',flush=True)

        controls=publish('controls',[dict(id='control',type='actions',items=[dict(id=kind,label=kind,kind=kind,instanceId=source['id']) for kind in ['inspect','stop','start']])])
        inspected=action(controls,'submit',blockId='control',actionId='inspect',requestId='inspect',values={});controls=inspected['card'];assert controls['events'][-1]['observed']['enabled'] and controls['events'][-1]['observed']['phase']=='running'
        action(controls,'action_execute',expected=400,nonce='invalid',requestId='no-confirm')
        stale_flag.write_text('test-only obsolete runtime snapshot')
        review=action(controls,'action_review',blockId='control',actionId='stop');assert review['targetName']==source['name'] and 'targetDigest' not in review and review['observed']['phase']=='running'
        stopped=action(controls,'action_execute',nonce=review['nonce'],requestId='stop-once',confirm=True)['card'];stopped=settled(stopped,'succeeded');assert not stopped['events'][-1]['observed']['enabled']
        again=action(stopped,'action_execute',nonce=review['nonce'],requestId='stop-once',confirm=True)['card'];assert len(again['events'])==2
        review=action(stopped,'action_review',blockId='control',actionId='start');started=action(stopped,'action_execute',nonce=review['nonce'],requestId='start-once',confirm=True)['card'];started=settled(started,'succeeded');api.wait(source,lambda d:d.get('ok'))
        stale_flag.unlink()
        assert not device.writes and all('nonce' not in e and 'runtimeGeneration' not in e and 'observedGeneration' not in e and 'targetDigest' not in e for e in started['events'])
        review=action(started,'action_review',blockId='control',actionId='start');state_file=home/'gateway/conversation-cards/cards.json';generation=next(c for c in json.loads(state_file.read_text())['cards'] if c['id']==started['id'])['actionReview']['runtimeGeneration']
        noop=action(started,'action_execute',nonce=review['nonce'],requestId='already-running',confirm=True)['card'];assert noop['events'][-1]['noChange'] and noop['events'][-1]['status']=='succeeded'
        action(noop,'action_review',blockId='control',actionId='stop');after_generation=next(c for c in json.loads(state_file.read_text())['cards'] if c['id']==started['id'])['actionReview']['runtimeGeneration'];assert generation==after_generation
        started=noop
        print('PASS stale published snapshots cannot misreport confirmed controls; duplicate requests and an already-running start never restart the source',flush=True)

        review=action(started,'action_review',blockId='control',actionId='stop');api.action('instance.stop',id=source['id']);action(started,'action_execute',expected=409,nonce=review['nonce'],requestId='old-control',confirm=True)
        api.action('instance.start',id=source['id']);api.wait(source,lambda d:d.get('ok'))
        state_file=home/'gateway/conversation-cards/cards.json';assert (state_file.stat().st_mode&0o777)==0o600
        api.process.send_signal(signal.SIGTERM);api.process.wait(25);persisted=json.loads(state_file.read_text());saved=next(c for c in persisted['cards'] if c['id']==started['id']);saved['events'][-1]['status']='running';saved['events'][-1]['createdAt']=time.time();state_file.write_text(json.dumps(persisted));api.process=subprocess.Popen([str(args.fixture.resolve()),str(api.port)],env=api.env,stdout=subprocess.DEVNULL,stderr=api.errors)
        deadline=time.monotonic()+10
        while True:
            try:restored=get(started);break
            except OSError:assert time.monotonic()<deadline;time.sleep(.025)
        assert restored['events'][-1]['status']=='uncertain' and get(card)['events'][-1]['feedbackState']=='requested';assert not device.writes
        print('PASS changed target state invalidates confirmation; restart restores inputs/events and marks unfinished control uncertain without replay',flush=True)

        api.action('instance.save',id=source['id'],plugin=source['plugin'],name=source['name'],enabled=False,config={**cfg,'pollInterval':.2})
        assert get(started)['targets'][0]['available'] is False
        action(started,'action_review',expected=409,blockId='control',actionId='start')
        points=api.action('variables',instanceId=source['id'])['points'];assert next(p for p in points if p['key']=='readonly')['writable'] is False
        print('PASS reconfigured action targets become unavailable and existing point write permissions remain intact',flush=True)

        for n in range(129):
            extra=api.action('instance.save',plugin=source['plugin'],name='Choice %03d'%n,enabled=False,config=cfg);api.instances.append(extra['id'])
        page=action(card,'options',blockId='connection',fieldId='source',selected=[extra['id']]);assert len(page['options'])==128 and page['nextOffset']==128 and page['selectedOptions'][0]['value']==extra['id']
        last=action(card,'options',blockId='connection',fieldId='source',offset=128);assert len(last['options'])==2
        found=action(card,'options',blockId='connection',fieldId='source',query='choice 128');assert len(found['options'])==1 and found['options'][0]['value']==extra['id']
        chosen=copy.deepcopy(values);chosen['connection']['source']=extra['id'];card=action(card,'input',mode='save',values=chosen);assert card['inputs']['connection']['source']==extra['id'];values=chosen
        print('PASS source choices search and paginate beyond 128 devices while preserving a selected item outside the first page',flush=True)

        for n in range(31):action(card,'submit',blockId='submit',actionId='continue',requestId='quota-'+str(n),values=values);card=get(card)
        action(card,'submit',expected=429,blockId='submit',actionId='continue',requestId='quota-full',values=values)
        assert len(get(card)['events'])==32 and not device.writes
        print('PASS immutable submission quota refuses overflow while preserving original idempotency history',flush=True)
    print('PASS 10 generic-card HTTP groups',flush=True)

if __name__=='__main__':main()
