"""Real installed Codex, loopback Responses stub and disposable files only.
Checks policy propagation through restart/resume and actual command enforcement.
"""
import gzip, http.client, json, os, shlex, subprocess, sys, tempfile, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from test_codex_resume import Gateway

outputs=[];requests=[]
class Provider(BaseHTTPRequestHandler):
    def log_message(self,*args):pass
    def do_POST(self):
        raw=self.rfile.read(int(self.headers['Content-Length']))
        if self.headers.get('Content-Encoding')=='gzip':raw=gzip.decompress(raw)
        body=json.loads(raw);requests.append(body);n=len(requests)
        value=outputs.pop(0)
        if isinstance(value,dict):
            names=[tool.get('name') for tool in body['tools']]
            name='exec_command' if 'exec_command' in names else 'shell_command'
            assert name in names,names
            args={'cmd' if name=='exec_command' else 'command':value['command']}
            if name=='exec_command':args.update(yield_time_ms=1000,max_output_tokens=512)
            if value.get('escalate'):args.update(sandbox_permissions='require_escalated',justification='Isolated permission test: write only to the disposable fixture directory.')
            item={'id':'fc_'+str(n),'type':'function_call','call_id':'call_'+str(n),'name':name,'arguments':json.dumps(args),'status':'completed'}
        else:
            item={'id':'msg_'+str(n),'type':'message','role':'assistant','status':'completed','content':[{'type':'output_text','text':value,'annotations':[]}]}
        result={'id':'resp_'+str(n),'object':'response','created_at':int(time.time()),'status':'completed','output':[item],
                'usage':{'input_tokens':20,'output_tokens':5,'total_tokens':25}}
        events=[{'type':'response.created','response':dict(result,status='in_progress',output=[])},
                {'type':'response.output_item.added','output_index':0,'item':dict(item,status='in_progress')},
                {'type':'response.output_item.done','output_index':0,'item':item},
                {'type':'response.completed','response':result}]
        payload=''.join('event: '+e['type']+'\ndata: '+json.dumps(e)+'\n\n' for e in events).encode()
        self.send_response(200);self.send_header('Content-Type','text/event-stream');self.send_header('Content-Length',str(len(payload)));self.end_headers();self.wfile.write(payload)

def next_event(r):
    event='';data=''
    while True:
        line=r.readline().decode().rstrip('\r\n')
        if not line and event:return event,json.loads(data)
        if line.startswith('event: '):event=line[7:]
        if line.startswith('data: '):data=line[6:]

codex=str(Path(sys.argv[1]).resolve())
provider=ThreadingHTTPServer(('127.0.0.1',0),Provider)
threading.Thread(target=provider.serve_forever,daemon=True).start()
try:
    # Outside-task target must not be under /tmp, an allowed workspace-write root.
    with tempfile.TemporaryDirectory(prefix='gw-permission-fixture-',dir='/root') as name:
        base=Path(name);home=base/'codex';work=base/'work';home.mkdir();work.mkdir()
        (home/'config.toml').write_text(
            'model="fixture-model"\nmodel_provider="fixture"\napproval_policy="never"\nsandbox_mode="read-only"\n'
            '[model_providers.fixture]\nname="Local test only"\nwire_api="responses"\nrequires_openai_auth=false\nsupports_websockets=false\n'
            'base_url="http://127.0.0.1:%d/v1"\n'%provider.server_port)
        original=(home/'config.toml').read_bytes()
        env={'PATH':'/usr/local/bin:/usr/bin:/bin','HOME':name,'CODEX_HOME':str(home),'LANG':'C.UTF-8',
             'NO_PROXY':'127.0.0.1,localhost','OTEL_SDK_DISABLED':'true','GW_SETTINGS_PATH':str(base/'settings.json'),
             'GW_PERMISSIONS_PATH':str(base/'permissions.json'),'GW_UPLOAD_DIR':str(base/'uploads'),
             'GW_DISABLE_NETWORK_SETUP':'1','GW_RNDIS_CONFIG':str(base/'rndis.ini'),'GW_NTP_CONFIG':str(base/'ntp.conf')}
        gateway=Gateway(codex,work,env)
        def save(sandbox,approval,network=False):
            def children():return subprocess.run(['ps','-o','pid=','--ppid',str(gateway.proc.pid)],stdout=subprocess.PIPE,text=True).stdout.strip()
            before=children()
            revision=gateway.call('/api/settings')['permissions']['revision']
            p=gateway.call('/api/settings/permissions',{'revision':revision,'sandbox':sandbox,'approvalPolicy':approval,'networkAccess':network,'confirmFullAccess':sandbox=='danger-full-access'})
            assert p['restartQueued']
            end=time.monotonic()+20
            while time.monotonic()<end:
                if children() and children()!=before and gateway.call('/api/status')['conn']['state']=='ready':break
                time.sleep(.05)
            else:raise AssertionError('permission save did not reconnect Codex')
        def run(label,command=None,approve=False):
            outputs.extend(([{'command':command,'escalate':approve}] if command else [])+['done '+label])
            conn=None
            if approve:
                conn=http.client.HTTPConnection('127.0.0.1',gateway.port,timeout=12);conn.request('GET','/api/events');stream=conn.getresponse();assert stream.status==200
            try:
                gateway.call('/api/threads/'+tid+'/turns',{'text':'Synthetic isolated test: '+label})
                if approve:
                    for _ in range(50):
                        event,data=next_event(stream)
                        if event=='approval_request':
                            assert data['kind']=='commandExecution' and str(base) in data['details']
                            gateway.call('/api/approvals/'+str(data['id']),{'decision':'accept','approvalKey':data['approvalKey']});break
                    else:raise AssertionError('missing approval request')
                gateway.wait_ready()
                assert not outputs,'Codex did not finish the expected tool round trip'
                assert 'done '+label in json.dumps(gateway.call('/api/threads/'+tid+'/items'))
            finally:
                if conn:conn.close()
        try:
            tid=gateway.call('/api/threads',{})['thread']['id']
            run('native default')
            assert not (base/'permissions.json').exists()
            save('read-only','never')
            run('read-only write denied','printf forbidden > '+shlex.quote(str(work/'denied')))
            assert not (work/'denied').exists()
            save('workspace-write','never')
            original_tid=tid;tid=gateway.call('/api/threads',{})['thread']['id']
            run('new thread workspace','printf new > '+shlex.quote(str(work/'new-thread')))
            assert (work/'new-thread').read_text()=='new';tid=original_tid
            run('workspace write','printf allowed > '+shlex.quote(str(work/'allowed')))
            assert (work/'allowed').read_text()=='allowed'
            run('outside write denied','printf forbidden > '+shlex.quote(str(base/'outside-denied')))
            assert not (base/'outside-denied').exists()
            network_command='/usr/bin/python3 -c '+shlex.quote('import socket; s=socket.create_connection(("127.0.0.1",'+str(provider.server_port)+'),2); s.close(); open('+repr(str(work/'network-ok'))+',"w").write("network")')
            run('network denied',network_command);assert not (work/'network-ok').exists()
            save('workspace-write','never',True)
            run('network allowed',network_command);assert (work/'network-ok').read_text()=='network'
            save('workspace-write','on-request')
            run('explicit approval','printf approved > '+shlex.quote(str(base/'approved')),approve=True)
            assert (base/'approved').read_text()=='approved'
            save('danger-full-access','never',True)
            run('full access write','printf full > '+shlex.quote(str(base/'full')))
            assert (base/'full').read_text()=='full'
            save('read-only','never')
            run('tightening permissions','printf forbidden > '+shlex.quote(str(base/'tightened')))
            assert not (base/'tightened').exists()
            native=(home/'config.toml').read_bytes()
            # Native thread/start may record trust for this disposable workspace.
            # The gateway must not overwrite model or native permission settings.
            assert native.startswith(original)
            added=native[len(original):].decode().strip()
            assert not added or added=='[projects.'+json.dumps(str(work))+']\ntrust_level = "trusted"'
            context=json.dumps(requests[-1]['input']);assert 'native default' in context and 'full access write' in context
            contexts=[]
            for file in (home/'sessions').rglob('*.jsonl'):
                for line in file.read_text().splitlines():
                    record=json.loads(line)
                    if record.get('type')=='turn_context':contexts.append(record['payload'])
            assert contexts,'no native turn contexts persisted'
            print(json.dumps({'passed':True,'codex':subprocess.check_output([codex,'--version'],text=True).strip(),
                  'same_thread':True,'new_thread':True,'policy_reconnects':6,'tool_enforcement':['read-only deny','workspace allow','workspace deny outside','network deny','network allow','user approval','full access allow','tighten deny'],
                  'provider_requests':len(requests),'native_permission_config_unchanged':True,'native_workspace_trust_recorded':bool(added),'provider':'loopback stub'},indent=2),flush=True)
        finally:gateway.close()
finally:provider.shutdown();provider.server_close()
