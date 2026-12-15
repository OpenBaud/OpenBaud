"""Verify native creation defaults, discovery and actual history over HTTP."""
import json
from pathlib import Path
import tempfile
import time

from test_history_api import Gateway, wait, ROOT
from test_plugin_dlt645 import Meter, ADDRESS, ENERGY, VOLTAGE, frame, reply


def main():
    with tempfile.TemporaryDirectory(prefix='gw-645-history-') as tmp:
        home = Path(tmp)
        meter = Meter()
        (home / 'history').mkdir()
        gw = Gateway(home, home / 'history')
        gw.env['GW_PLUGIN_SERIAL_PORTS'] = meter.path
        (home / 'device-config').write_text(json.dumps({'fixture': {'file-map': {'COM3': meter.path}}}))
        gw.start(ROOT / 'tests/httpd_fixture')
        try:
            task = gw.action('task.create', requestId='meter-history', goal='Read energy and voltage',
                             protocol='dlt645-2007', answers=dict(connection='serial', port='COM3', meterAddress=ADDRESS))
            prepared = gw.action('native.prepare', taskId=task['id'], definition=dict(points=[ENERGY, VOLTAGE]))
            cfg, draft = prepared['setup']['config'], prepared['nativeDraft']
            assert prepared['setup']['ready'] and cfg['meterAddress'] == ADDRESS, prepared['setup']
            assert cfg['channels']['device'] == dict(transport='serial', path='COM3', baud=2400,
                                                     dataBits=8, parity='even', stopBits=1, rs485=False)
            assert cfg['preambleBytes'] == 4 and cfg['pollInterval'] == 10
            pkg = gw.action('native.save', taskId=task['id'], definition=draft)
            device = gw.action('instance.save', plugin=pkg['id'], name='Meter', config=cfg, enabled=True, history=True)
            meter.expect('00010000')
            meter.send(reply('00010000', '00001234'))
            meter.expect('02010100')
            meter.send(frame(0xd1, b'\x02'))

            def current():
                rows = gw.action('variables', instanceId=device['id'])['points']
                return rows if rows[0].get('hasValue') else None

            energy, voltage = wait('meter sources', current)
            assert not energy['writable'] and not voltage['writable']
            assert energy['value'] == 12.34 and not voltage['hasValue']
            for _ in range(3):
                data = gw.action('call', id=device['id'], tool='read_status', arguments={})
                assert not data['ok'] and data['channels'][1]['exceptionCode'] == 2

            def series():
                datasets = gw.get('/api/history/datasets')['items']
                if not datasets or datasets[0]['seriesCount'] != 2:
                    return None
                items = gw.get('/api/history/datasets/%s/series' % datasets[0]['id'])['items']
                return {item['key']: item for item in items}

            points = wait('two history series', series)
            assert points['energy']['unit'] == 'kWh' and points['voltage']['unit'] == 'V'
            ids = [points[k]['id'] for k in ('energy', 'voltage')]
            latest = gw.post('/api/history/latest', dict(seriesIds=ids))['items']
            assert latest[0]['lastObserved']['value'] == 12.34
            assert latest[1]['lastObserved']['quality'] == 'bad' and not latest[1]['lastGood']
            now = int(time.time() * 1000)
            raw = gw.post('/api/history/query', dict(seriesIds=ids, fromMs=now-60000, toMs=now+1000, resolution='raw'))
            assert [len(s['buckets']) for s in raw['series']] == [1, 1], raw
            print('PASS meter task defaults, read-only sources and one history sample per attempted DI')
        finally:
            gw.stop()
            meter.close()


if __name__ == '__main__':
    main()
