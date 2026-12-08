#!/usr/bin/env python3
"""Deterministic protocol peer; never connects to Codex or a model."""
import fcntl
import heapq
import itertools
import json
import os
from pathlib import Path
import selectors
import signal
import sys
import time

mode = os.environ.get('FAKE_MODE', '')
state = Path(os.environ['FAKE_STATE'])
count = int(state.read_text()) + 1 if state.exists() else 1
state.write_text(str(count))
Path(str(state) + '.pid').write_text(str(os.getpid()))
if mode == 'stubborn':
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
if mode == 'pipe_stall':
    fcntl.fcntl(0, getattr(fcntl, 'F_SETPIPE_SZ', 1031), 4096)

selector = selectors.DefaultSelector()
selector.register(0, selectors.EVENT_READ)
pending = []
seq = itertools.count()
buffer = b''
approval_thread = None
attachment_inputs = {}
deleted = set()
loaded = set()
thread_catalog = Path(str(state) + '.threads.json')
created_threads = set(json.loads(thread_catalog.read_text())) if mode == 'plugin_context' and thread_catalog.exists() else set()
plugin_thread_counts = {}
if mode == 'ui':
    from web_fixture import MARKDOWN

def send(obj):
    sys.stdout.write(json.dumps(obj, ensure_ascii=False, separators=(',', ':')) + '\n')
    sys.stdout.flush()

def schedule(obj, delay=0):
    heapq.heappush(pending, (time.monotonic() + delay, next(seq), obj))

def receive(m):
    global approval_thread
    method = m.get('method')
    if method is None and m.get('id') == 700:
        if approval_thread:
            schedule({'method': 'turn/completed', 'params': {'threadId': approval_thread, 'turn': {'status': 'completed'}}}, .05)
            approval_thread = None
        return
    if 'id' not in m:
        if method == 'initialized' and mode == 'pipe_stall':
            time.sleep(30)
        return
    p = m.get('params', {})
    if (mode.startswith('resume') and method in ('turn/start', 'thread/resume')) or (mode == 'plugin_context' and method in ('thread/start', 'turn/start', 'thread/delete')):
        with Path(str(state) + '.rpc.jsonl').open('a') as log:
            log.write(json.dumps({'boot':count, 'method':method, 'params':p}) + '\n')
    result, delay = {}, 0
    if method == 'initialize':
        if mode == 'handshake_hang' and count == 1:
            return
        result = {'serverInfo': 'fixture'}
    elif method == 'thread/list':
        result = {'data': [{'id': 'fixture', 'name': 'Fixture'}]}
        if 'fixture' in attachment_inputs:
            result['data']=[{'id':'fixture','preview':''.join(x.get('text','') for x in attachment_inputs['fixture'])}]
        if mode == 'pagination':
            assert p.get('limit') == 40 and p.get('useStateDbOnly') is True and p.get('sortKey') == 'updated_at'
            result = {'data':[{'id':'old' if p.get('cursor') else 'first','name':p.get('searchTerm','page')}],
                      'nextCursor':None if p.get('cursor') else 'page:+/2'}
            if p.get('cursor'): assert p['cursor'] == 'page:+/2'
    elif method == 'thread/start':
        tid = 'fixture'
        if mode == 'plugin_context':
            delay = float(os.environ.get('FAKE_PLUGIN_START_DELAY',0))
            workspace = Path(p['cwd']).name
            plugin_thread_counts[workspace] = plugin_thread_counts.get(workspace, 0) + 1
            tid = 'plugin-' + workspace + ('-' + str(plugin_thread_counts[workspace]) if plugin_thread_counts[workspace] > 1 else '')
            while tid in created_threads:
                plugin_thread_counts[workspace] += 1
                tid = 'plugin-' + workspace + '-' + str(plugin_thread_counts[workspace])
        created_threads.add(tid)
        if mode == 'plugin_context':thread_catalog.write_text(json.dumps(sorted(created_threads)))
        result = {'thread': {'id': tid}}
    elif mode == 'large_output' and method == 'thread/read':
        assert p == {'threadId':'fixture','includeTurns':False}
        result = {'thread':{'id':'fixture','status':{'type':'idle'}}}
    elif method == 'thread/resume':
        assert p == {'threadId':'fixture', 'excludeTurns':True}
        if mode == 'resume_hang': return
        loaded.add(p['threadId'])
        result = {'thread': {'id': p['threadId'], 'turns': []}}
        delay = .25
    elif method == 'thread/items/list':
        tid = p.get('threadId', '')
        if tid == 'never':
            return
        if tid == 'slow':
            delay = 1.5
        text = 'large-' + 'x' * 900000 if tid == 'large' else tid
        result = {'data': [{'turnId': 'turn-fixture', 'item': {'type': 'agentMessage', 'text': text}}]}   # real 0.153 shape
        if mode == 'ui':
            ui_items = [{'type':'agentMessage','text':'更早记录 '+str(i)} for i in range(34)] + [
                {'type':'userMessage','content':[{'type':'text','text':'展示设备状态、表格和代码'}]},
                {'type':'commandExecution','command':'echo fixture-only','status':'completed','aggregatedOutput':'模拟命令输出\n'*80},
                {'type':'agentMessage','text':MARKDOWN}]
            result = {'data':[{'item':item} for item in (ui_items[:-30] if p.get('cursor') else ui_items[-30:])],
                      'nextCursor':None if p.get('cursor') else 'ui-older'}
        if tid in attachment_inputs:
            result['data'].insert(0, {'item': {'type': 'userMessage', 'content': attachment_inputs[tid]}})
        if mode == 'pagination':
            assert p.get('limit') == 30 and p.get('sortDirection') == 'desc'
            result = {'data':[{'item':{'type':'agentMessage','text':str(i)}} for i in (range(30,0,-1) if p.get('cursor') else range(60,30,-1))],
                      'nextCursor':None if p.get('cursor') else 'item:+/2'}
            if p.get('cursor'): assert p['cursor'] == 'item:+/2'
        elif p.get('sortDirection') == 'desc': result['data'].reverse()
    elif method == 'thread/delete':
        tid = p.get('threadId')
        if mode == 'plugin_context' and tid not in created_threads:
            schedule({'id':m['id'], 'error':{'code':-32600, 'message':'fixture deletion refused'}})
            return
        assert tid == 'fixture' or mode == 'plugin_context' and tid in created_threads, 'tests may delete only their own fixture'
        delay = .25
        deleted.add(tid)
        schedule({'method':'thread/deleted','params':{'threadId':tid}}, .26)
    elif method == 'turn/interrupt':
        schedule({'method':'turn/completed','params':{'threadId':p['threadId'],'turn':{'id':p['turnId'],'status':'interrupted'}}},.01)
    elif method == 'turn/start':
        text = p['input'][0]['text']
        if mode == 'large_output':
            with Path(str(state)+'.starts').open('a') as log:
                log.write('start\n')
            turn = {'id':'big-turn','status':'inProgress'}
            route = {'threadId':p['threadId'],'turnId':turn['id']}
            output = ('工具 "example" \\ path\n' * 120000)
            item = {'aggregatedOutput':output,'type':'commandExecution','id':'read','status':'completed'}
            schedule({'id':m['id'],'result':{'turn':turn}})
            schedule({'method':'turn/started','params':dict(route,turn=turn)},.01)
            if text == 'unknown result':
                schedule({'params':dict(details=output,**route),'method':'unknown/result'},.02)
                return
            schedule({'params':dict(delta=output,itemId='read',**route),'method':'item/commandExecution/outputDelta'},.02)
            schedule({'params':dict(item=item,**route),'method':'item/completed'},.03)
            schedule({'params':dict(turn={'items':[item], 'status':'completed','id':turn['id']},**route),
                      'method':'turn/completed'},.04)
            return
        if text == 'hold-for-task-delete':
            schedule({'id':m['id'],'result':{'turn':{'id':'turn-fixture'}}})
            schedule({'method':'turn/started','params':{'threadId':p['threadId'],'turnId':'turn-fixture'}},.01)
            return
        if mode.startswith('resume') and p['threadId'] not in loaded:
            schedule({'id':m['id'], 'error':{'code':-32600, 'message':'thread not found: '+p['threadId']}})
            return
        if text == 'reject-attachments':
            schedule({'id':m['id'], 'error':{'code':-32600, 'message':'fixture turn rejected'}}, .3)
            return
        if text == 'completion-failure':
            turn = {'id':'turn-failed', 'status':'inProgress'}
            schedule({'id':m['id'], 'result':{'turn':turn}})
            schedule({'method':'turn/started','params':{'threadId':p['threadId'],'turn':turn}}, .05)
            failed = dict(turn, status='failed', error={'message':'fixture provider timed out, private-fixture-value'})
            schedule({'method':'turn/completed','params':{'threadId':p['threadId'],'turn':failed}}, .15)
            return
        if any(x['type'] in ('mention', 'localImage') for x in p['input']):
            attachment_inputs[p['threadId']] = p['input']
            Path(str(state) + '.input.json').write_text(json.dumps(p['input']))
            Path(str(state) + '.context.json').write_text(json.dumps(p.get('additionalContext') or {}))
        if any(x.get('type') == 'text' and x.get('text', '').startswith('[GW-AGENT gateway apps v1]') for x in p['input']):
            Path(str(state) + '.apps-input.json').write_text(json.dumps(p['input']))   # gateway apps (docs/95 §7)
        if text == 'hang':
            return
        if text == 'fail':
            schedule({'id': m['id'], 'error': {'code': -1, 'message': 'thread not found: fixture'}})
            return
        result = {'turn': {'id': 'turn-fixture'}}
        schedule({'method': 'turn/started', 'params': {'threadId': p['threadId']}}, .05)
        if mode == 'ui':
            schedule({'method':'item/started','params':{'threadId':p['threadId'],'item':{'id':'ui-message','type':'agentMessage'}}},.06)
            schedule({'method':'item/completed','params':{'threadId':p['threadId'],'item':{'id':'ui-message','type':'agentMessage','text':MARKDOWN}}},.1)
        if text == 'approval-reconnect':
            approval_thread = p['threadId']
            schedule({'id':700, 'method':'item/commandExecution/requestApproval', 'params': {'threadId':p['threadId'], 'kind':'fixture', 'command':'echo fixture', 'reason':'reconnect regression'}}, .07)
        elif text.startswith('delay '):   # the turn ends later, e.g. after the test changed files
            words = text.split()
            turn_id = words[2] if len(words) > 2 else result['turn']['id']
            result['turn']['id'] = turn_id
            schedule({'method': 'turn/completed', 'params': {'threadId': p['threadId'], 'turn': {'id':turn_id, 'status':'completed'}}}, float(words[1]))
        else:
            schedule({'method': 'turn/completed', 'params': {'threadId': p['threadId'], 'turn': {'status': 'completed'}}}, .15)
    schedule({'id': m['id'], 'result': result}, delay)

while True:
    now = time.monotonic()
    while pending and pending[0][0] <= now:
        send(heapq.heappop(pending)[2])
    timeout = max(0, pending[0][0] - time.monotonic()) if pending else None
    for key, _ in selector.select(timeout):
        data = os.read(key.fd, 65536)
        if not data:
            if mode == 'stubborn':
                time.sleep(30)
            sys.exit(0)
        buffer += data
        while b'\n' in buffer:
            line, buffer = buffer.split(b'\n', 1)
            receive(json.loads(line))
