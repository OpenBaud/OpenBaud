#!/usr/bin/env python3
"""72-hour steady-state write record for docs/91 §13 (run hourly by a transient systemd timer):
appends one JSON line with the eMMC's sectors written and write requests, the history volume's
writes, journal commits of both file systems, the eMMC life estimates, the history status
counters and the size of Codex's log database. `report` turns the lines into daily rates.
Read-only apart from the log file.
usage: history_write_log.py sample LOG [MAX_LINES] | report LOG"""
import json, os, subprocess, sys, time, urllib.request

def disk(name):
    try: f = open('/sys/block/%s/stat' % name).read().split()
    except OSError: return None   # no history volume (history on the root partition)
    return dict(writeRequests=int(f[4]), sectorsWritten=int(f[6]))

def jbd2(name):
    try: return int(open('/proc/fs/jbd2/%s-8/info' % name).readline().split()[0])
    except OSError: return None

def text(path):
    try: return open(path).read().strip()
    except OSError: return None

def history():
    try:
        env = dict(x.split('=', 1) for x in open('/proc/%s/environ' % subprocess.check_output(
            ['systemctl', 'show', 'gw-agent', '-p', 'MainPID', '--value'], text=True).strip(), 'rb').read().decode(errors='replace').split('\0') if '=' in x)
        req = urllib.request.Request('http://127.0.0.1:8080/api/history/status', headers={'X-GW-Token': env['GW_TOKEN']})
        s = json.load(urllib.request.urlopen(req, timeout=10))
        return {k: s.get(k) for k in ('state', 'commitMs', 'committedRecords', 'walSyncs', 'usageBytes', 'rawBytes', 'summaryBytes',
                                      'walBytes', 'droppedSamples', 'paused', 'latestOnly', 'storageFault', 'walCorrupt')}
    except Exception as e:  # the record goes on when the service is down
        return dict(error=str(e)[:200])

def sample(log, limit):
    lines = open(log).read().splitlines() if os.path.exists(log) else []
    if len(lines) >= limit:
        subprocess.run(['systemctl', 'stop', 'gw-history-72h.timer'], capture_output=True); return
    row = dict(t=round(time.time()), bootId=text('/proc/sys/kernel/random/boot_id'), mmc=disk('mmcblk0'), volume=disk('loop0'),
               rootJournal=jbd2('mmcblk0p3'), volumeJournal=jbd2('loop0'), lifeTime=text('/sys/block/mmcblk0/device/life_time'),
               preEol=text('/sys/block/mmcblk0/device/pre_eol_info'), history=history(),
               codexLogBytes=sum(os.path.getsize('/root/.codex/' + n) for n in os.listdir('/root/.codex') if n.startswith('logs_')))
    with open(log, 'a') as f:
        f.write(json.dumps(row) + '\n'); f.flush(); os.fsync(f.fileno())

def report(log):
    rows = [json.loads(l) for l in open(log)]
    out, prev = [], rows[0]
    for r in rows[1:]:
        if r['bootId'] != prev['bootId']: prev = r; continue   # counters restart at boot
        span = r['t'] - prev['t']; day = 86400 / span
        out.append(dict(hours=round(span / 3600, 2), mmcMiBPerDay=round((r['mmc']['sectorsWritten'] - prev['mmc']['sectorsWritten']) * 512 * day / 2**20, 1),
                        volumeMiBPerDay=round((r['volume']['sectorsWritten'] - prev['volume']['sectorsWritten']) * 512 * day / 2**20, 1) if r['volume'] and prev['volume'] else 0,
                        writeRequestsPerSecond=round((r['mmc']['writeRequests'] - prev['mmc']['writeRequests']) / span, 2),
                        rootJournalPerSecond=round((r['rootJournal'] - prev['rootJournal']) / span, 3),
                        volumeJournalPerSecond=round((r['volumeJournal'] - prev['volumeJournal']) / span, 3) if r['volumeJournal'] is not None and prev['volumeJournal'] is not None else 0))
        prev = r
    total = dict(samples=len(rows), hours=round((rows[-1]['t'] - rows[0]['t']) / 3600, 1), lifeTime=[rows[0]['lifeTime'], rows[-1]['lifeTime']],
                 preEol=[rows[0]['preEol'], rows[-1]['preEol']])
    if out:
        for k in ('mmcMiBPerDay', 'volumeMiBPerDay', 'writeRequestsPerSecond', 'rootJournalPerSecond', 'volumeJournalPerSecond'):
            w = sum(x['hours'] for x in out); total[k] = round(sum(x[k] * x['hours'] for x in out) / w, 3)
    print(json.dumps(dict(total=total, hourly=out[-6:]), indent=1))

if __name__ == '__main__':
    if sys.argv[1] == 'sample': sample(sys.argv[2], int(sys.argv[3]) if len(sys.argv) > 3 else 73)
    else: report(sys.argv[2])
