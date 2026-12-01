"""Explicit plaintext MQTT transport, authentication, lifecycle and pool bounds.

All traffic uses a private native runtime fixture and loopback-only forwarding.
No production protocol configuration or physical device is touched.
"""
import argparse,asyncio,contextlib,json,logging
from pathlib import Path
from test_plugin_ua import Runtime,Tunnel,free_port
from test_mqtt_broker import Client

async def run(args):
    rt=await Runtime().start(args.fixture,args.ssh);checks=[];clients=[]
    def passed(name):checks.append({'case':name,'ok':True});print('PASS '+name,flush=True)
    try:
        baseline=await rt.request('resources');port=free_port()
        definition={'protocol':'mqtt-broker'}
        cfg={'transportSecurity':'none','listenAddress':'127.0.0.1','port':port,'maxConnections':64,
             'accounts':[{'username':'test-user','password':'test-password','clientPrefix':'device-','publishPrefix':'line/','subscribePrefix':'line/','allTopics':False}]}
        async def start_broker(config):
            await rt.request('start',id='plain-broker',plugin='mode-test',version='1.0.0',native=definition,config=config,tools=[{'name':'read_status'}])
            return await rt.wait('plain-broker',lambda s:s.get('data',{}).get('state')=='listening')
        for bad in [{k:v for k,v in cfg.items() if k!='transportSecurity'},{**cfg,'transportSecurity':'invalid'},{**cfg,'transportSecurity':False}]:
            await rt.request('validate',expected=422,id='bad-mode',plugin='mode-test',native=definition,config=bad)
        state=await start_broker(cfg);assert state['data']['transportSecurity']=='none' and not state['data']['tlsRequired']
        passed('only an explicit None transport starts certificate-free Broker; omitted and invalid modes retain TLS validation')
        async with Tunnel(args.ssh,port):
            class Host:pass
            host=Host();host.port=port;host.ctx=None;host.clients=clients
            sub=Client(host,'device-sub');sub.subscribe(('line/#',2));pub=Client(host,'device-pub')
            pub.publish('line/value',b'\x00\xffplain',qos=2,retain=True);sub.message('line/value',b'\x00\xffplain',qos=2)
            bad=Client(host,'device-bad',password=b'wrong');assert bad.connack==(0x20,b'\0\4');bad.closed()
            pub.send(0x82,b'\0\x01\0\x01#\x01');pub.expect(0x90,b'\0\x01\x80')
            passed('plain TCP preserves binary QoS2, retained publishing, password authentication and topic ACL')
            client_def={'protocol':'mqtt-client','subscriptions':[{'key':'rx','name':'Receive','topic':'line/input','qos':1}],
                        'publications':[{'key':'tx','name':'Send','topic':'line/output','qos':1}]}
            client_cfg={'transportSecurity':'none','channels':{'device':{'transport':'tcp','host':'127.0.0.1','port':port}},
                        'clientId':'device-native','username':'test-user','password':'test-password','keepAlive':1,'timeoutMs':10000,
                        'reconnectMinMs':200,'reconnectMaxMs':1000,'will':{'enabled':True,'topic':'line/offline','payload':'offline','encoding':'utf8','qos':1,'retain':False}}
            await rt.request('start',id='plain-client',plugin='mode-test',version='1.0.0',native=client_def,config=client_cfg,
                             tools=[{'name':'mqtt_publish'},{'name':'read_status'}])
            native=await rt.wait('plain-client',lambda s:s.get('data',{}).get('ok'))
            assert native['data']['mqttConnected'] and not native['data']['tlsAuthenticated'] and native['data']['transportSecurity']=='none'
            pub.publish('line/input',b'from-independent-client',qos=1);sub.message('line/input',b'from-independent-client',qos=1)
            await rt.wait('plain-client',lambda s:s.get('data',{}).get('message',{}).get('topic')=='line/input')
            await rt.request('call',expected=0,id='plain-client',tool='mqtt_publish',arguments={'key':'tx','payload':'from-native-client'})
            sub.message('line/output',b'from-native-client',qos=1)
            await rt.wait('plain-client',lambda s:s.get('data',{}).get('lastPublish',{}).get('acknowledged'))
            await asyncio.sleep(1.3);assert (await rt.request('inspect',id='plain-client'))['data']['ok']
            passed('native plaintext MQTT Client connects, subscribes, publishes with confirmed QoS1 and maintains keepalive without TLS claims')
            extra=[Client(host,'device-extra-'+str(i)) for i in range(32)]
            await rt.wait('plain-broker',lambda s:s.get('data',{}).get('connections')==35)
            resources=await rt.request('resources');assert resources['threads']==baseline['threads']+1,(baseline,resources)
            for peer in extra:peer.close()
            await rt.request('stop',id='plain-client');await rt.wait('plain-client',lambda s:s.get('phase')=='stopped')
            await asyncio.sleep(.15);sub.none(.2)
            pub.close();sub.close();await rt.request('remove',id='plain-client')
            passed('35 plaintext connections need only the Broker event thread; graceful native stop suppresses Will')
        await rt.request('stop',id='plain-broker');await rt.wait('plain-broker',lambda s:s.get('phase')=='stopped');await rt.request('remove',id='plain-broker')
        final=await rt.request('resources');assert final['fds']==baseline['fds'] and final['threads']==baseline['threads'],(baseline,final)
        passed('stop releases all listener/connection descriptors and the Broker thread with no crypto pool allocated')
    finally:
        for client in clients:
            with contextlib.suppress(Exception):client.close(False)
        await rt.close()
    result={'ok':True,'checks':checks}
    if args.json:Path(args.json).write_text(json.dumps(result,indent=2)+'\n',encoding='utf-8')
    print(json.dumps(result,indent=2))

if __name__=='__main__':
    logging.basicConfig(level=logging.ERROR);parser=argparse.ArgumentParser();parser.add_argument('--fixture',default=str(Path(__file__).resolve().parent/'plugin_runtime_fixture'));parser.add_argument('--ssh');parser.add_argument('--json')
    asyncio.run(run(parser.parse_args()))
