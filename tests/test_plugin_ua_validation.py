#!/usr/bin/env python3
"""Reject malformed conversions before installation; verify real UA scaling.

All packages, sessions and writes use a private HOME and loopback RAM nodes.
The optional alternate HTTP fixture permits comparison with an unfixed build.
"""
import argparse,copy,json,tempfile
from pathlib import Path
from test_plugin_creation import Api,port
from test_plugin_modbus_server import Client as ModbusClient, config as modbus_config, mapping

ROOT=Path(__file__).resolve().parents[1]

def main():
    parser=argparse.ArgumentParser()
    parser.add_argument('--root',type=Path,default=ROOT)
    parser.add_argument('--http-fixture',type=Path)
    parser.add_argument('--json',type=Path)
    args=parser.parse_args();root=args.root.resolve();checks=[]
    def passed(name,**evidence):
        checks.append(dict(case=name,ok=True,**evidence));print('PASS '+name,flush=True)
    with tempfile.TemporaryDirectory(prefix='gw-ua-conversion-',dir=root/'.build') as temporary:
        api=Api(root,Path(temporary),{},fixture=args.http_fixture)
        try:
            point=dict(key='value',name='Value',nodeId='ns=2;s=value',type='float64',writable=True)
            task=api.action('task.create',requestId='ua-invalid-conversions',goal='Validate UA conversion fields',protocol='opcua-client')
            valid=api.action('native.prepare',taskId=task['id'],definition=dict(points=[point]))['nativeDraft']
            endpoint='opc.tcp://127.0.0.1:%d/conversion'%port()
            client_config=dict(endpointUrl=endpoint,securityMode='None',securityPolicy='None',applicationUri='urn:validation:client',
                namespaceUri='urn:validation:data',intervalMs=100,timeoutMs=10000,subscribe=True)
            directory=Path(task['workspace'])/'package';(directory/'.codex-plugin').mkdir(parents=True)
            (directory/'.codex-plugin/plugin.json').write_text(json.dumps(dict(name=valid['id'],version=valid['version'],description=valid['name'])))
            cases=0;rejections=0
            for field in ('scale','offset'):
                for value in ('0.1',None,True,False,[],{}):
                    bad=copy.deepcopy(valid);bad['points'][0][field]=value
                    api.action('native.validate',expected=400,definition=bad)
                    api.action('native.prepare',expected=400,taskId=task['id'],definition=bad)
                    api.action('native.save',expected=400,definition=bad,taskId=task['id'])
                    api.action('native.trial',expected=400,definition=bad,config=client_config)
                    # The package import/install path must not bypass the same
                    # validation used by native draft and save operations.
                    (directory/'gateway-plugin.json').write_text(json.dumps(bad))
                    api.action('install',expected=422,directory=str(directory))
                    cases+=1;rejections+=5
            assert api.action('task.get',id=task['id'])['nativeDraft']==valid
            assert not api.action('list')['plugins']
            passed('invalid conversion types rejected by validation, prepare, save, trial and package installation',cases=cases,rejections=rejections)
            for scale in (0,-0.0):
                bad=copy.deepcopy(valid);bad['points'][0]['scale']=scale
                api.action('native.validate',expected=400,definition=bad)
            passed('zero scale stays forbidden on writable points')

            server_config=dict(endpointUrl=endpoint,listenAddress='127.0.0.1',maxConnections=8,allowedClients=['127.0.0.1/32'],
                securityMode='None',securityPolicy='None',applicationUri='urn:validation:server',namespaceUri='urn:validation:data',allowWrite=True,
                mappings=[
                    dict(key='value',name='Local value',type='float64',source='local',initial=21.5,writable=True),
                    dict(key='second',name='Second value',type='float64',source='local',initial=5,writable=True),
                    dict(key='blocked',name='Read-only value',type='float64',source='local',initial=6,writable=False),
                    dict(key='mapped',name='Mapped value',type='float64',source='instance',sourceInstance='missing-source',sourceKey='word',maxAgeMs=5000,writable=True)])
            server_draft=api.create('opcua-server');server=api.save(server_draft,server_config)
            api.action('instance.start',id=server['id']);api.wait(server,lambda d:d.get('state')=='listening')
            # Omitting conversion fields must retain scale=1 and offset=0.
            # Explicit zero is legal for read-only points; negative scales work.
            points=[point,dict(point,key='scaled',name='Scaled',scale=.1,offset=100),
                dict(point,key='zero',name='Zero',writable=False,scale=0,offset=-7),
                dict(point,key='negative',name='Negative',scale=-2,offset=3)]
            client_draft=api.create('opcua-client',dict(points=points),client_config);client=api.save(client_draft,client_config)
            api.action('instance.start',id=client['id'])
            def values(data):return {p['key']:p['value'] for p in data.get('channels',[]) if p.get('quality')=='good'}
            expected=dict(value=21.5,scaled=102.15,zero=-7,negative=-40)
            initial=api.wait(client,lambda d:d.get('ok') and values(d)==expected)
            passed('missing defaults, fractional scale, offset, read-only zero and negative scale preserve engineering readings',values=values(initial))
            api.action('call',id=client['id'],tool='opcua_write',arguments={'values':[dict(key='scaled',value=103)]})
            api.wait(client,lambda d:d.get('lastWrite',{}).get('delivery')=='server_acknowledged' and values(d)==dict(value=30,scaled=103,zero=-7,negative=-57))
            raw=api.wait(server,lambda d:d['channels'][0]['value']==30)
            passed('engineering write 103 inversely converts to raw 30 and refreshes overlapping node aliases',serverValue=raw['channels'][0]['value'])

            batch_config=dict(client_config,subscribe=False,intervalMs=4500)
            batch_points=[dict(point,key=key,name=key,nodeId='ns=2;s='+node)
                          for key,node in [('value','value'),('alias','value'),('second','second'),('blocked','blocked'),('mapped','mapped')]]
            batch_draft=api.create('opcua-client',dict(points=batch_points),batch_config,request_id='ua-batch-validation')
            batch=api.save(batch_draft,batch_config)
            api.action('instance.start',id=batch['id'])
            api.wait(batch,lambda d:d.get('state')=='connected' and values(d).get('value')==30)

            def write_batch(items,delivery):
                sent=api.action('call',id=batch['id'],tool='opcua_write',arguments=dict(values=[dict(key=key,value=value) for key,value in items]))
                result=api.wait(batch,lambda d:d.get('lastWrite',{}).get('requestId')==sent['requestId'] and d['lastWrite']['delivery']==delivery)
                return result['lastWrite']['statusCodes']

            for second,codes in [('mapped',[0x80730000,0x80730000]),('blocked',[0x80730000,0x803b0000])]:
                assert write_batch([('value',99),(second,88)],'server_rejected')==codes
                assert values(api.status(server))['value']==30
            before=api.status(batch)['lastWrite']
            api.action('call',expected=400,id=batch['id'],tool='opcua_write',
                       arguments=dict(values=[dict(key='value',value=99),dict(key='alias',value=88)]))
            assert api.status(batch)['lastWrite']==before
            assert values(api.status(server))['value']==30
            assert write_batch([('value',31),('second',7)],'server_acknowledged')==[0,0]
            api.wait(server,lambda d:values(d)==dict(value=31,second=7,blocked=6))
            passed('mixed, invalid and duplicate write batches have no partial effects; valid local batches commit')

            downstream_config=modbus_config()
            downstream_config['mappings']=[dict(mapping('mapped',type='float32'),source='instance',
                sourceInstance=batch['id'],sourceKey='value',maxAgeMs=1500,writable=False)]
            downstream_draft=api.create('modbus-tcp-server')
            downstream=api.save(downstream_draft,downstream_config)
            api.action('instance.start',id=downstream['id'])
            api.wait(downstream,lambda d:d.get('state')=='listening')
            downstream_peer=ModbusClient(downstream_config['port'])
            try:
                read=bytes.fromhex('0300000002')
                aged=api.wait(batch,lambda d:d['channels'][0]['ageMs']>=1700)
                assert downstream_peer.call(read)==bytes.fromhex('8304')
                old_observation=aged['channels'][0]['observedMs']
                api.wait(batch,lambda d:d['channels'][0]['observedMs']>old_observation)
                assert downstream_peer.call(read)==bytes.fromhex('030441f80000')
            finally:downstream_peer.close()
            passed('OPC UA status refresh preserves receipt time and mapped reads recover on a new sample')
        finally:api.close()
    report=dict(ok=True,groups=len(checks),checks=checks,physicalDeviceTested=False)
    if args.json:args.json.write_text(json.dumps(report,indent=2)+'\n')

if __name__=='__main__':main()
