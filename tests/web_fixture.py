"""Local UI fixture. No model, device access or real credentials. Bind loopback only."""
import argparse
import json
import mimetypes
from pathlib import Path
import queue
import secrets
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlsplit, parse_qs

ROOT = Path(__file__).resolve().parents[1] / 'web'
AUTH = False
TICKETS = set()
SETUP = {'permissions':{'configured':False,'invalid':False,'revision':0},'model':{'configured':True,'model':'UI fixture'},'network':{'devices':[]}}
PLUGIN_DATA = {'plugins':[], 'instances':[], 'runtime':[], 'tasks':[], 'serialPorts':['/dev/ttyS8','/dev/ttyS3'],
               'serialMappingStatus':'ready', 'serialPortOptions':[{'name':'COM1','path':'/dev/ttyS8','available':True,'allowed':True},
               {'name':'COM2','path':'/dev/ttyS3','available':True,'allowed':True}, {'name':'COM5','path':'/dev/ttyACM0','available':False,'allowed':True}]}
MARKDOWN = '''## 网关状态示例

这是一条用于界面回归的**模拟回复**。所有数据均为测试数据。

| 接口 | 状态 | 地址 |
| --- | --- | --- |
| eth0 | UP | 192.0.2.7 |
| wlan0 | DOWN | 暂无地址 |

1. 检查链路状态。
2. 确认网络地址。

```sh
ip address show
printf '%s\\n' 'This is a long code line: ''' + '0123456789' * 12 + ''''
```

> 操作前可先查看命令内容。

[文档链接](https://example.com/)
'''
threads = [{'id': 'demo-markdown', 'title': 'Markdown、表格与代码示例'}, {'id': 'demo-b', 'title': '另一个会话'}]
history = {'demo-markdown': [{'type': 'user_message', 'input': [{'text': '展示设备状态、表格和代码'}]}, {'type': 'agent_message', 'text': MARKDOWN}], 'demo-b': [{'type': 'agent_message', 'text': '这是会话 B，切换时不应混入其他会话的流式内容。'}]}
listeners, active = [], None
lock = threading.Lock()

def emit(event, data):
    with lock:
        for target in listeners: target.put((event, data))

def status():
    return {'auth': AUTH, 'version': '0.2.1', 'build': '20260923-web6', 'sampledAt': int(time.time()),
            'conn': {'state': 'turn_running' if active else 'ready', 'threadId': active['threadId'] if active else ''},
            'modem': {'available': True, 'sim': 'READY', 'registration': 'REGISTERED', 'operator': 'TEST', 'csq': -75},
            'net': {'host': 'fixture-gateway', 'uptime': 86400, 'load1': 0.3,
                    'mem': {'totalKb': 524288, 'availKb': 262144},
                    'storage': {'totalBytes': 2147483648, 'availBytes': 1073741824},
                    'wan': {'managed': True, 'internetOnline': True, 'hasDefaultRoute': True,
                            'activeInterface': 'eth0', 'error': False},
                    'ifs': [{'name': 'eth0', 'state': 'up', 'ip': '192.0.2.7'},
                            {'name': 'usb1', 'state': 'down', 'ip': ''}]},
            'led': {'hwManaged': True, 'mode': 'gpio'}}

def run_turn(turn):
    global active
    tid = turn['threadId']
    emit('conn_state', {'state': 'turn_running', 'threadId': tid})
    emit('turn_started', {'threadId': tid, 'turnId': 'fixture-turn'})
    if '审批' in turn['text']:
        turn['approvalKey'] = secrets.token_hex(16)
        emit('approval_request', {'threadId': tid, 'id': 100, 'approvalKey': turn['approvalKey'], 'kind': '测试审批', 'command': 'echo fixture-only', 'reason': '这是隔离测试，不执行命令。', 'ttlSec': 60})
        turn['approval'].wait(60)
        emit('approval_closed', {'threadId': tid, 'id': 100, 'approvalKey': turn['approvalKey'], 'by': 'web', 'decision': turn.get('decision', 'decline')})
    emit('item_started', {'threadId': tid, 'itemId': 'm', 'type': 'agentMessage'})
    text = ''
    for chunk in (MARKDOWN + '\n' + '\n'.join(str(i) + '. 流式输出测试' for i in range(1, 80))).splitlines(keepends=True):
        if turn['stop'].wait(.25): break
        text += chunk
        emit('text_delta', {'threadId': tid, 'itemId': 'm', 'delta': chunk})
    history[tid].append({'type': 'agent_message', 'text': text})
    emit('item_completed', {'threadId': tid, 'item': {'id': 'm', 'type': 'agentMessage', 'text': text}})
    active = None
    emit('conn_state', {'state': 'ready', 'threadId': tid})
    emit('turn_completed', {'threadId': tid, 'status': 'interrupted' if turn['stop'].is_set() else 'completed'})

class Handler(BaseHTTPRequestHandler):
    def log_message(self, *_): pass
    def send_json(self, data, code=200):
        content = json.dumps(data, ensure_ascii=False).encode()
        self.send_response(code); self.send_header('Content-Type', 'application/json'); self.send_header('Content-Length', str(len(content))); self.end_headers(); self.wfile.write(content)
    def do_GET(self):
        path = urlsplit(self.path).path
        if path == '/viewport':
            content=b'<!doctype html><meta charset="utf-8"><title>390 px responsive fixture</title><p>Isolated 390 x 844 CSS viewport; synthetic data only.</p><iframe title="Mobile fixture" src="/" style="width:390px;height:844px;border:1px solid #888"></iframe>'
            self.send_response(200);self.send_header('Content-Type','text/html; charset=utf-8');self.send_header('Content-Length',str(len(content)));self.end_headers();self.wfile.write(content);return
        if AUTH and path.startswith('/api/') and self.headers.get('X-GW-Token') != 'fixture-token':
            ticket = parse_qs(urlsplit(self.path).query).get('ticket', [''])[0]
            with lock:
                allowed = path == '/api/events' and ticket in TICKETS
                if allowed: TICKETS.remove(ticket)
            if not allowed: return self.send_json({'error': 'unauthorized'}, 401)
        if path == '/api/status': return self.send_json(status())
        if path == '/api/settings': return self.send_json(SETUP)
        if path == '/api/settings/lanbridge': return self.send_json(SETUP.get('lanbridge',{}))
        if path == '/api/plugins': return self.send_json(PLUGIN_DATA)
        if path == '/api/threads': return self.send_json({'threads': threads})
        if path.endswith('/items'): return self.send_json({'items': history.get(path.split('/')[3], [])})
        if path.endswith('/files'):
            tid=path.split('/')[3]
            return self.send_json({'threadId':tid,'files':[{'id':'f'*32,'name':'插件测试包.tar.gz','size':7000}] if tid=='demo-markdown' else []})
        if path == '/api/events':
            self.send_response(200); self.send_header('Content-Type', 'text/event-stream'); self.send_header('Cache-Control', 'no-cache'); self.end_headers()
            target = queue.Queue()
            with lock: listeners.append(target)
            target.put(('hello', {})); target.put(('conn_state', {**status()['conn'], 'threadId': active['threadId'] if active else ''}))
            try:
                while True:
                    try: event, data = target.get(timeout=5)
                    except queue.Empty: event, data = 'telemetry', status()
                    self.wfile.write(('event: ' + event + '\ndata: ' + json.dumps(data, ensure_ascii=False) + '\n\n').encode()); self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError): pass
            finally:
                with lock: listeners.remove(target)
            return
        file = ROOT / ('index.html' if path == '/' else path.lstrip('/'))
        if file.parent != ROOT or not file.is_file(): return self.send_json({'error': 'not found'}, 404)
        content = file.read_bytes()
        self.send_response(200); self.send_header('Content-Type', mimetypes.guess_type(file.name)[0] or 'application/octet-stream'); self.send_header('Cache-Control', 'no-store'); self.send_header('Content-Length', str(len(content))); self.end_headers(); self.wfile.write(content)
    def do_POST(self):
        global active
        path = urlsplit(self.path).path
        if AUTH and self.headers.get('X-GW-Token') != 'fixture-token': return self.send_json({'error':'unauthorized'},401)
        data = json.loads(self.rfile.read(int(self.headers.get('Content-Length', 0))) or b'{}')
        if path == '/api/events/ticket':
            if self.headers.get('X-GW-Setup') != '1': return self.send_json({'error':'guard'},403)
            ticket = secrets.token_hex(16)
            with lock: TICKETS.add(ticket)
            return self.send_json({'ticket':ticket})
        if path == '/api/settings/lanbridge' and 'lanbridge' in SETUP:
            if self.headers.get('X-GW-Setup')!='1':return self.send_json({'error':'guard'},403)
            s=SETUP['lanbridge'];action=data.get('action')
            if action in ('apply','import','provision','restart','restore'):
                if data.get('revision')!=s['revision']:return self.send_json({'error':'LAN Bridge 配置已变化，请重新读取后再应用'},409)
                self.server.lb_previous=json.loads(json.dumps(s))
                s['previous']={**s['config'],'configured':s['configured'],'active':s['active'],'autostart':s['autostart']}
                s.update(pending=True,canConfirm=True,actionId='ui-only',remainingSec=120,phase='confirm',message='LAN Bridge 更改等待确认；120 秒内未保留将自动恢复')
                s.update(configured=True,invalid=False,canCancel=True)
                s['active']=data.get('enabled',s['active']);s['autostart']=data.get('autostart',s['autostart'])
                s['config'].update({k:data[k] for k in ('port','addressMode','address') if k in data})
                s['runtime'].update(wireguard=s['active'],vxlan=s['active'],bridge=bool(s['config'].get('port')) and s['active'],lastHandshake=int(time.time()) if s['active'] else 0)
                s['revision']+='x'
                for p in s.get('ports',[]):p['attached']=s['active'] and p['name']==s['config'].get('port')
            elif action in ('confirm','cancel'):
                if action=='cancel' and hasattr(self.server,'lb_previous'):s.clear();s.update(self.server.lb_previous)
                s.update(pending=False,canConfirm=False,phase='idle',remainingSec=0,message='LAN Bridge 更改已保留' if action=='confirm' else '已恢复 LAN Bridge 原配置和运行状态')
            elif action=='check':s['probe']={'target':data.get('target') or '100.64.0.1','kind':'lan' if data.get('target') else 'hub','result':'reachable','checkedAt':int(time.time()),'revision':s['revision']}
            return self.send_json(s)
        if path == '/api/settings/permissions':
            # Only in-memory fixture state; no device or Codex permissions change.
            if self.headers.get('X-GW-Setup')!='1':return self.send_json({'error':'guard'},403)
            if data.get('revision')!=SETUP['permissions']['revision']:return self.send_json({'error':'权限配置已更新，请重新读取后保存'},409)
            SETUP['permissions']={k:data[k] for k in ('sandbox','approvalPolicy','networkAccess')}
            SETUP['permissions'].update(configured=True,invalid=False,revision=data['revision']+1,restartQueued=True)
            return self.send_json(SETUP['permissions'])
        if path == '/api/plugins':
            action=data.get('action')
            if action=='task.create':
                task={'id':'ui-task-'+str(len(PLUGIN_DATA['tasks'])), 'goal':data['goal'], 'phase':'draft'};PLUGIN_DATA['tasks'].append(task)
                return self.send_json(task)
            if action=='task.update':
                task=next(t for t in PLUGIN_DATA['tasks'] if t['id']==data['id']);task.update({k:v for k,v in data.items() if k not in ('action','id')});return self.send_json(task)
            if action=='instance.save':
                item={**data,'id':data.get('id') or 'ui-device'};PLUGIN_DATA['instances']=[i for i in PLUGIN_DATA['instances'] if i['id']!=item['id']]+[item];return self.send_json(item)
            return self.send_json({'ok':True})
        if path == '/api/threads':
            tid = 'demo-' + str(len(threads))
            thread = {'id': tid, 'title': '新的测试会话'}; threads.insert(0, thread); history[tid] = []
            return self.send_json({'thread': thread})
        if path.endswith('/turns'):
            if active: return self.send_json({'error': 'busy'}, 409)
            if data.get('text') == '发送失败': return self.send_json({'error': '模拟发送失败'}, 503)
            tid = path.split('/')[3]
            history[tid].append({'type': 'user_message', 'input': [{'text': data['text']} ]})
            active = {'threadId': tid, 'text': data['text'], 'stop': threading.Event(), 'approval': threading.Event()}
            threading.Thread(target=run_turn, args=(active,), daemon=True).start()
            return self.send_json({'turn': {'id': 'fixture-turn'}})
        if path.endswith('/interrupt'):
            if active: active['stop'].set(); active['approval'].set()
            return self.send_json({})
        if path.startswith('/api/approvals/'):
            if not active or data.get('approvalKey') != active.get('approvalKey'):
                return self.send_json({'error':'approval expired'},409)
            active['decision'] = data['decision']; active['approval'].set()
            return self.send_json({})
        self.send_json({'error': 'not found'}, 404)

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', type=int, default=8089)
    parser.add_argument('--auth', action='store_true', help='Enable fixture-token (test credential only)')
    parser.add_argument('--plugins', action='store_true', help='Show explicit simulated plugin data')
    parser.add_argument('--lanbridge', action='store_true', help='Show synthetic LAN Bridge state; no device actions')
    parser.add_argument('--lanbridge-empty', action='store_true', help='Start the synthetic LAN Bridge without an assignment')
    args = parser.parse_args(); AUTH = args.auth
    if args.lanbridge:
        SETUP['lanbridge']={'available':True,'configured':True,'keySet':True,'active':False,'autostart':False,'busy':False,'pending':False,'revision':'fixture1','phase':'idle',
            'publicKey':'SYNTHETIC PUBLIC KEY FOR UI TEST ONLY','signatureVerified':True,'canRestore':True,'serviceState':'inactive','serviceResult':'success',
            'message':'UI fixture: simulated LAN Bridge; no device access',
            'config':{'port':'','addressMode':'none','address':'','siteId':42,'tunnelAddress':'100.64.42.2','hubAddress':'100.64.0.1','endpoint':'hub.example:51820','mtu':1370},
            'runtime':{'wireguard':False,'vxlan':False,'bridge':False,'lastHandshake':0,'receivedBytes':0,'sentBytes':0},
            'ports':[{'name':'eth0','label':'eth0','blocked':True,'reason':'网口已有网络地址、外网路由或其他网桥用途'},{'name':'eth1','label':'eth1','blocked':False}]}
        if args.lanbridge_empty:SETUP['lanbridge'].update(configured=False,invalid=True)
    if args.plugins:
        sample=json.loads((ROOT.parent/'sdk/example/gateway-plugin.json').read_text());sample.update(installed=True,enabled=True,canRollback=True)
        PLUGIN_DATA['plugins']=[sample]
        for key,name,description in [
            ('sim-uart','Simulated UART reader','UI fixture: collect readings from a serial device.'),
            ('sim-mqtt','Simulated MQTT bridge','UI fixture: publish device readings to a broker.'),
            ('sim-relay','Simulated TCP relay controller with a deliberately long display name','UI fixture: long names and descriptions must remain readable without widening the page.')]:
            PLUGIN_DATA['plugins'].append({**sample,'id':key,'name':name,'description':description,'enabled':key!='sim-relay','canRollback':False})
        PLUGIN_DATA['instances']=[{'id':'ui-device','plugin':sample['id'],'name':'Simulated workbench device','enabled':True,'config':{'channels':{'device':{'transport':'tcp','host':'192.0.2.10','port':1502}}}}]
        PLUGIN_DATA['runtime']=[{'id':'ui-device','phase':'running','connectedChannels':1,'receivedAt':int(time.time()),'data':{'value':42,'source':'simulation'}}]
        PLUGIN_DATA['tasks']=[{'id':'ui-task-existing','goal':'Connect a workshop meter and publish readings','phase':'needs_input','message':'Protocol identified. One connection detail is missing.','questions':[{'id':'station-id','title':'What is the meter station address?'}]}]
    print(f'UI fixture: http://127.0.0.1:{args.port}/', flush=True)
    with ThreadingHTTPServer(('127.0.0.1', args.port), Handler) as server:
        try: server.serve_forever()
        except KeyboardInterrupt: pass
