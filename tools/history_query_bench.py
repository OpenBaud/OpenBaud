#!/usr/bin/env python3
"""Query latency on the target device (docs/91 §13 step 4): typical page and
model-tool reads against a seeded store served by the HTTP fixture, cold
(page cache dropped once) and warm. Token from GW_TOKEN; prints JSON.
usage: history_query_bench.py BASE_URL [repeats]"""
import json, os, statistics, sys, time, urllib.request

BASE = sys.argv[1].rstrip('/'); N = int(sys.argv[2]) if len(sys.argv) > 2 else 10
H = {'X-GW-Token': os.environ['GW_TOKEN'], 'X-GW-Setup': '1', 'Content-Type': 'application/json'}

def call(path, body=None):
    req = urllib.request.Request(BASE + path, data=None if body is None else json.dumps(body).encode(), headers=H)
    t = time.perf_counter()
    with urllib.request.urlopen(req, timeout=60) as r: data = r.read()
    return (time.perf_counter() - t) * 1000, data

def tool(**arguments):
    return call('/api/plugins/mcp', dict(jsonrpc='2.0', id=1, method='tools/call', params=dict(name='gateway_history', arguments=arguments)))

def drop_caches():
    os.sync(); open('/proc/sys/vm/drop_caches', 'w').write('3\n')

sets = json.loads(call('/api/history/datasets?sort=recent')[1])['items']
by = {d['name']: d for d in sets}
live, old = by['1 号换热站'], by['2 号锅炉']
series = json.loads(call('/api/history/datasets/%s/series' % live['id'])[1])['items']
ids = [s['id'] for s in series][:4]
old_ids = [s['id'] for s in json.loads(call('/api/history/datasets/%s/series' % old['id'])[1])['items']]
now = int(time.time() * 1000)
q = lambda sids, span, width=960: lambda: call('/api/history/query', dict(seriesIds=sids, fromMs=now - span, toMs=now, viewportWidth=width))
cases = [
    ('datasets list', lambda: call('/api/history/datasets?sort=recent')),
    ('detail 1h, 4 points, 960 px', q(ids, 3600000)),
    ('detail 24h, 4 points, 960 px', q(ids, 86400000)),
    ('detail 7d, 4 points, 960 px', q(ids, 7 * 86400000)),
    ('overlay 30d, 3 points (removed source)', q(old_ids, 30 * 86400000)),
    ('raw 10 min, 1 point', lambda: call('/api/history/query', dict(seriesIds=ids[:1], fromMs=now - 600000, toMs=now, resolution='raw', maxVertices=4000))),
    ('card 24h, 3 points, 640 px', q(ids[:3], 86400000, 640)),
    ('tool summary 24h, 4 points', lambda: tool(action='summary', seriesIds=ids, range='24h')),
    ('tool summary 7d, 4 points', lambda: tool(action='summary', seriesIds=ids, range='7d')),
]
out = []
for name, fn in cases:
    drop_caches(); cold, data = fn()
    warm = sorted(fn()[0] for _ in range(N))
    p95 = warm[min(len(warm) - 1, int(round(0.95 * (len(warm) - 1))))]
    out.append(dict(case=name, coldMs=round(cold, 1), warmP50Ms=round(statistics.median(warm), 1), warmP95Ms=round(p95, 1), responseBytes=len(data)))
status = json.loads(call('/api/history/status')[1])
counts = {}   # raw samples still stored: each series from its own raw start
text = lambda reply: json.loads(json.loads(reply[1])['result']['content'][0]['text'])
for d in sets:
    for s in text(tool(action='discover', datasetId=d['id'], limit=64))['series']:
        if not s.get('rawFrom'): continue
        reply = text(tool(action='summary', seriesIds=[s['seriesId']], **{'from': s['rawFrom']}, limit=1))
        counts[s['seriesId']] = reply['series'][0]['samples'] if 'series' in reply else 0
samples = sum(counts.values())
print(json.dumps(dict(cases=out, store={k: status.get(k) for k in ('usageBytes', 'rawBytes', 'summaryBytes', 'walBytes', 'datasets', 'series')},
                      samples=samples, rawBytesPerSample=round(status['rawBytes'] / samples, 1) if samples else None), ensure_ascii=False, indent=1))
