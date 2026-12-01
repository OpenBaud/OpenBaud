"""Confirmation, deferred start and replay through real HTTP and isolated PTYs."""
import contextlib,json,subprocess,tempfile,time
from pathlib import Path
from test_plugin_creation import Api,Meter

ROOT=Path(__file__).resolve().parents[1]

def main():
    with contextlib.ExitStack() as stack:
        meter=Meter(serial=True);stack.callback(meter.close)
        home=Path(stack.enter_context(tempfile.TemporaryDirectory(prefix='gw-setup-',dir=ROOT/'.build')))
        api=Api(ROOT,home,{'COM1':meter.path});stack.callback(api.close)
        point=dict(key='temperature',name='Temperature',function=3,address=0,type='float32',byteOrder='ABCD')
        task=api.action('task.create',protocol='modbus-rtu',requestId='setup-rtu',goal='每0.1秒采集温度',
                        answers=dict(port='COM1',parameters='9600 8 N 1'))
        task=api.action('native.prepare',taskId=task['id'],definition=dict(points=[point]))
        cfg=task['setup']['config'];assert task['phase']=='review' and task['setup']['ready']
        assert cfg['channels']['device']==dict(transport='serial',path='COM1',baud=9600,dataBits=8,parity='none',stopBits=1)
        assert cfg['pollInterval']==.1 and not api.action('list')['instances'] and meter.reads==0
        api.action('task.update',id=task['id'],threadId='setup-thread')
        task=api.action('task.get',id=task['id'])
        api.action('task.update',id=task['id'],phase='working')
        working=api.action('task.get',id=task['id'])
        api.action('task.activate',id=task['id'],revision=working['setup']['revision'],config=cfg,start=True,expected=409)
        task=api.action('native.prepare',taskId=task['id'],definition=dict(points=[point]))
        before=(home/'gateway/state.json').read_bytes()
        for _ in range(2):assert api.action('task.get',id=task['id'])['setup']['config']==cfg
        assert (home/'gateway/state.json').read_bytes()==before
        api.action('task.activate',id=task['id'],revision='stale',config=cfg,start=True,expected=409)
        assert not api.action('list')['plugins'] and not api.action('list')['instances']
        print('PASS submitted serial settings and collection interval prefill validated review; stale confirmation and read-only previews do not create resources',flush=True)

        payload=dict(id=task['id'],revision=task['setup']['revision'],config=cfg,name='Confirmed temperature',start=False)
        saved=api.action('task.activate',**payload);ident=saved['setup']['instanceId'];api.instances.append(ident);api.packages.append(saved['plugin'])
        assert ident==task['id'] and saved['setup']['state']=='saved' and not saved['setup']['enabled']
        assert meter.reads==0
        for _ in range(3):assert api.action('task.activate',**payload)['setup']['instanceId']==ident
        catalog=api.action('list');assert len(catalog['instances'])==1 and not catalog['instances'][0]['enabled']
        print('PASS save-for-later installs and configures one stopped device; repeated or unacknowledged saves reuse its durable identity',flush=True)

        renamed = api.action('task.activate', **(payload | dict(revision=saved['setup']['revision'], name='Renamed meter')))
        assert renamed['setup']['name'] == 'Renamed meter' and renamed['setup']['revision'] != saved['setup']['revision']
        assert renamed['setup']['instanceId'] == ident and not renamed['setup']['enabled'] and meter.reads == 0
        assert api.action('list')['instances'][0]['name'] == 'Renamed meter'
        api.action('task.activate', expected=409, **(payload | dict(revision=saved['setup']['revision'])))
        payload['name'] = 'Renamed meter'
        print('PASS name-only edits persist on the same stopped device and invalidate older edit revisions',flush=True)

        current=api.action('task.get',id=task['id']);payload.update(revision=current['setup']['revision'],start=True)
        started=api.action('task.activate',**payload);assert started['setup']['enabled'] and started['setup']['instanceId']==ident
        instance=next(i for i in api.action('list')['instances'] if i['id']==ident)
        api.wait(instance,lambda d:d.get('ok') and d['channels'][0]['value']==25.5)
        deadline=time.monotonic()+3
        while meter.reads<3:assert time.monotonic()<deadline;time.sleep(.03)
        previous=next(r for r in api.action('list')['runtime'] if r['id']==ident)['rxBytes']
        for _ in range(3):assert api.action('task.activate',**payload)['setup']['instanceId']==ident
        assert len(api.action('list')['instances'])==1
        assert next(r for r in api.action('list')['runtime'] if r['id']==ident)['rxBytes']>=previous
        print('PASS confirmation starts actual PTY acquisition and repeated acknowledgements do not recreate or restart the running device',flush=True)

        api.process.terminate();api.process.wait(timeout=25)
        api.process=subprocess.Popen([str(ROOT/'tests/httpd_fixture'),str(api.port)],env=api.env,stdout=subprocess.DEVNULL,stderr=api.errors)
        for _ in range(120):
            try:catalog=api.action('list');break
            except OSError:time.sleep(.025)
        else:raise AssertionError('Restart did not become ready')
        assert len(catalog['instances'])==1 and catalog['instances'][0]['id']==ident
        assert api.action('task.activate',**payload)['setup']['instanceId']==ident
        api.wait(instance,lambda d:d.get('ok') and d['channels'][0]['value']==25.5)
        api.action('instance.stop',id=ident)
        print('PASS confirmed device link, configuration and replay protection survive a gateway process restart',flush=True)

        missing=api.action('task.create',protocol='modbus-tcp',requestId='setup-missing',goal='Configure another meter')
        missing=api.action('native.prepare',taskId=missing['id'],definition=dict(points=[point]))
        assert missing['phase']=='needs_input' and not missing['setup']['ready']
        api.action('task.activate',id=missing['id'],revision=missing['setup']['revision'],config=missing['setup']['config'],start=True,expected=400)
        assert len(api.action('list')['plugins'])==1 and len(api.action('list')['instances'])==1
        bad=api.action('task.create',protocol='modbus-rtu',requestId='setup-invalid',goal='Configure serial meter',answers=dict(port='COM1',parameters='9600 8 N 9'))
        bad=api.action('native.prepare',taskId=bad['id'],definition=dict(points=[point]))
        assert not bad['setup']['ready'] and 'baud' not in bad['setup']['config']['channels']['device']
        print('PASS missing network targets and malformed submitted serial parameters remain actionable incomplete configurations without installing or starting devices',flush=True)

        api.action('task.update',id=missing['id'],answers=dict(address='127.0.0.1:2502'))
        filled=api.action('native.prepare',taskId=missing['id'],definition=dict(points=[point]))
        assert filled['setup']['ready'] and filled['setup']['config']['channels']['device']['port']==2502
        old_revision=filled['setup']['revision']
        changed=api.action('native.prepare',taskId=missing['id'],definition=dict(points=[dict(point,address=2)]))
        assert changed['setup']['revision']!=old_revision
        api.action('task.activate',id=changed['id'],revision=old_revision,config=filled['setup']['config'],start=False,expected=409)
        print('PASS newly supplied connection facts complete the existing task and point changes invalidate an earlier confirmation',flush=True)

        resources=[len(api.action('list')[key]) for key in ('plugins','instances')]
        for protocol,answers in [
            ('modbus-tcp-server',dict(connection='network',address='192.0.2.7:2502')),
            ('mqtt-broker',dict(connection='network',address='192.0.2.7:2883')),
            ('modbus-rtu-slave',dict(connection='serial',port='COM2',parameters='19200 8 E 2')),
            ('opcua-server',dict(connection='network',address='opc.tcp://192.0.2.7:4841/prefill'))]:
            service=api.action('task.create',protocol=protocol,requestId='prefill-'+protocol,goal='Prefill optional service connection',answers=answers)
            service=api.action('native.prepare',taskId=service['id'],definition={});config=service['setup']['config']
            if protocol=='modbus-rtu-slave':
                assert (config['path'],config['baud'],config['parity'],config['stopBits'])==('COM2',19200,'even',2)
                assert 'dataBits' not in config
            elif protocol=='opcua-server':assert config['endpointUrl']==answers['address']
            else:assert config['listenAddress']=='192.0.2.7' and config['port']==(2502 if protocol=='modbus-tcp-server' else 2883)
            if protocol=='modbus-tcp-server':
                explicit=dict(listenAddress='127.0.0.1',port=3502,unitId=1,maxConnections=8,idleTimeoutSec=60,allowedClients=['127.0.0.1/32'],mappings=[dict(key='local',name='Local',area='holding',address=0,type='uint16',byteOrder='AB',writable=False,source='local',initial=0)])
                service=api.action('native.prepare',taskId=service['id'],definition={},config=explicit)
                assert service['setup']['config']==explicit
        bad=api.action('task.create',protocol='modbus-rtu-slave',requestId='prefill-invalid-slave',goal='Keep malformed serial facts incomplete',answers=dict(port='COM2',parameters='19200 8 E 9'))
        bad=api.action('native.prepare',taskId=bad['id'],definition={})
        assert not bad['setup']['ready'] and 'baud' not in bad['setup']['config']
        assert resources==[len(api.action('list')[key]) for key in ('plugins','instances')]
        print('PASS optional connection facts prefill all four service confirmation cards, explicit generated config takes precedence, and malformed RTU facts stay incomplete without installing or starting services',flush=True)

if __name__=='__main__':main()
