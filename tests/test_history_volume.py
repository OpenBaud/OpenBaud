#!/usr/bin/env python3
"""History volume faults on a real loop ext4 volume (docs/91 §9.2, §13): an ext4 error under
load turns the volume read-only (errors=remount-ro, as gw-history-volume mounts it). Recording
must turn into a reported storage fault while acquisition and HTTP keep working and latest
readings keep advancing; after fsck and a remount, everything committed before the fault is
still there. Needs root, util-linux and e2fsprogs: run on the target device.
usage: test_history_volume.py [--fixture tests/httpd_fixture]"""
import argparse, os, subprocess, sys, tempfile, time
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_history_api as h

def sh(*args): return subprocess.run(args, check=True, capture_output=True, text=True).stdout.strip()

def recording(gw, device):
    points = [dict(key='temp', name='温度', unit='℃', function=3, address=0, type='float32', byteOrder='ABCD'),
              dict(key='count', name='计数', function=3, address=2, type='uint16', byteOrder='AB')]
    package = gw.action('native.save', definition=dict(id='volume-meter', name='Volume meter', version='1.0.0', protocol='modbus-tcp', points=points))
    config = dict(channels={'device': dict(transport='tcp', host='127.0.0.1', port=device.port)}, unitId=1, pollInterval=.2, timeoutMs=300)
    gw.action('instance.save', plugin=package['id'], name='卷故障表', enabled=True, config=config, history=True)
    return h.wait('dataset', lambda: (lambda d: d['items'][0] if d['total'] == 1 else None)(gw.get('/api/history/datasets')))

def raw_count(gw, series):
    now = int(time.time() * 1000)
    r = gw.post('/api/history/query', {'seriesIds': [series], 'fromMs': now - 600000, 'toMs': now + 1000, 'resolution': 'raw', 'maxVertices': 4000})
    count = r['columns'].index('count')
    return sum(b[count] for b in r['series'][0]['buckets'])

def main():
    parser = argparse.ArgumentParser(); parser.add_argument('--fixture', type=Path, default=h.ROOT / 'tests/httpd_fixture'); args = parser.parse_args()
    if os.geteuid():
        print('SKIP history volume faults: needs root'); return
    device = h.Device()
    with tempfile.TemporaryDirectory(prefix='gw-history-volume-', dir='/dev/shm') as temp:
        home = Path(temp); image = home / 'volume.img'; mnt = home / 'mnt'; mnt.mkdir()
        sh('truncate', '-s', '64M', str(image)); dev = sh('losetup', '--find', '--show', str(image)); name = os.path.basename(dev)
        options = 'noatime,lazytime,errors=remount-ro,nodev,nosuid,noexec'; gw = None
        try:
            sh('mkfs.ext4', '-q', '-m', '0', dev); sh('mount', '-o', options, dev, str(mnt))
            uuid = sh('blkid', '-s', 'UUID', '-o', 'value', dev); store = mnt / 'store'; store.mkdir()
            gw = h.Gateway(home, store); gw.env['GW_HISTORY_VOLUME_UUID'] = uuid; gw.env.pop('GW_HISTORY_FLASH_SYS', None)
            status = gw.start(args.fixture); assert status['state'] == 'ready' and status['volumeUuid'] == uuid, status
            dataset = recording(gw, device)
            series = next(s for s in gw.get('/api/history/datasets/%s/series' % dataset['id'])['items'] if s['key'] == 'count')['id']
            h.wait('commits', lambda: gw.get('/api/history/status')['walSyncs'] >= 5)
            # An ext4 error under load: the volume goes read-only.
            Path('/sys/fs/ext4/%s/trigger_fs_error' % name).write_text('gw-agent history volume fault test')
            assert 'ro' in sh('findmnt', '-no', 'OPTIONS', str(mnt)).split(',')
            s = h.wait('storage fault', lambda: (lambda s: s if s.get('storageFault') else None)(gw.get('/api/history/status')), 30)
            assert s['state'] == 'ready' and s.get('storageError') and not s['walCorrupt'], s
            committed = s['committedRecords']
            seen = gw.get('/api/history/datasets')['items'][0]['lastObservedMs']
            h.wait('latest readings advance', lambda: gw.get('/api/history/datasets')['items'][0]['lastObservedMs'] > seen + 1000)
            s = gw.get('/api/history/status'); assert s['storageFault'] and s['committedRecords'] == committed, s
            runtime = {x['id']: x for x in gw.get('/api/plugins')['runtime']}
            assert all(x['phase'] == 'running' for x in runtime.values()), runtime
            log = gw.stop()
            assert log.count('设备历史写入失败') <= 3, log[-1500:]   # once per reason, not every retry
            print('PASS read-only volume: storage fault reported, acquisition and latest readings continue, no retry log flood', flush=True)
            # Recovery: fsck and a fresh mount; data committed before the fault is intact.
            sh('umount', str(mnt)); subprocess.run(['fsck.ext4', '-fy', dev], capture_output=True)
            sh('mount', '-o', options, dev, str(mnt))
            gw = h.Gateway(home, store); gw.env['GW_HISTORY_VOLUME_UUID'] = uuid; gw.env.pop('GW_HISTORY_FLASH_SYS', None)
            status = gw.start(args.fixture)
            assert status['state'] == 'ready' and not status.get('storageFault') and not status['walCorrupt'], status
            assert status['committedRecords'] >= committed, (status, committed)
            before = raw_count(gw, series); assert before > 0
            h.wait('recording resumes', lambda: raw_count(gw, series) > before)
            gw.stop()
            print('PASS recovery: after fsck and remount the committed history is intact and recording resumes', flush=True)
        finally:
            if gw and gw.process and gw.process.poll() is None: gw.process.kill(); gw.process.wait(10)
            subprocess.run(['umount', str(mnt)], capture_output=True); subprocess.run(['losetup', '-d', dev], capture_output=True)
    device.close()

if __name__ == '__main__':
    main()
