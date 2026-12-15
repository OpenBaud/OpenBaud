#!/usr/bin/env python3
"""Independent DL/T 645-2007 meter on a private, allow-listed PTY."""
import argparse
import os
from pathlib import Path
import pty
import select
import termios
import time
from test_plugin_modbus_server import Runtime

ROOT = Path(__file__).resolve().parents[1]
ADDRESS = '123456789012'
ENERGY = dict(key='energy', name='Energy', di='00010000')
VOLTAGE = dict(key='voltage', name='Voltage', di='02010100')


def config(path):
    channel = dict(transport='serial', path=path, baud=2400, dataBits=8, parity='even', stopBits=1)
    return dict(channels={'device': channel}, meterAddress=ADDRESS, pollInterval=.2, timeoutMs=400)


def frame(control, data, address=ADDRESS):
    body = (b'\x68' + bytes.fromhex(address.zfill(12))[::-1] + bytes((0x68, control, len(data))) +
            bytes((x + 0x33) % 256 for x in data))
    return body + bytes((sum(body) % 256, 0x16))


def reply(di, bcd, **kw):
    return frame(0x91, bytes.fromhex(di)[::-1] + bytes.fromhex(bcd)[::-1], **kw)


class Meter:
    def __init__(self):
        self.master, self.slave = pty.openpty()
        self.path = os.ttyname(self.slave)
        self.original = termios.tcgetattr(self.slave)

    def reset(self):
        # Linux PTYs discard PARENB and reject an otherwise identical second
        # tcsetattr with EINVAL. Restore the PTY between independent opens.
        termios.tcsetattr(self.slave, termios.TCSANOW, self.original)

    def expect(self, di, preamble=4):
        expected = b'\xfe' * preamble + frame(0x11, bytes.fromhex(di)[::-1])
        data = b''
        while len(data) < len(expected):
            assert select.select([self.master], [], [], 3)[0], ('missing read', di, data.hex())
            data += os.read(self.master, len(expected) - len(data))
        assert data == expected, (data.hex(), expected.hex())
        return data

    def send(self, data):
        assert os.write(self.master, data) == len(data)

    def close(self):
        os.close(self.master)
        os.close(self.slave)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--fixture', type=Path, default=ROOT / 'tests/plugin_runtime_fixture')
    args = parser.parse_args()
    meter = Meter()
    os.environ['GW_PLUGIN_SERIAL_PORTS'] = meter.path
    rt = Runtime(args.fixture)
    cfg = config(meter.path)

    def start(points, settings=cfg, expected=0, **kw):
        rt.request('start', expected=expected, id='meter', plugin='electricity', version='1.0.0',
                   native=dict(protocol='dlt645-2007', points=points), config=settings,
                   tools=[dict(name='read_status')], **kw)
        if expected:
            rt.request('remove', id='meter')

    try:
        for bad in ['', '999999999999', 'AA1234', '1234567890123', 123]:
            start([ENERGY], dict(cfg, meterAddress=bad), 422)
        for bad in [dict(preambleBytes=5), dict(preambleBytes=-1), dict(timeoutMs=0), dict(pollInterval=-1),
                    dict(channels={'device': dict(cfg['channels']['device'], transport='tcp')}),
                    dict(channels={'device': dict(cfg['channels']['device'], baud=1e99)})]:
            start([ENERGY], dict(cfg, **bad), 422)
        for bad in [dict(di='F0001234'), dict(di='0001000'), dict(di='0001000g'), dict(di=10000),
                    dict(writable=True), dict(type='bool'), dict(scale='1'), dict(bytes=8, decimals=1),
                    dict(bytes=2, decimals=5), dict(bytes=2, decimals=2, signed=1)]:
            start([dict(ENERGY, **bad)], expected=422)
        for points in [[], [ENERGY, ENERGY], [dict(ENERGY, key=str(x)) for x in range(33)]]:
            start(points, expected=422)
        assert not select.select([meter.master], [], [], .05)[0]
        print('PASS invalid address, DI, transport, format, bounds and writes rejected before opening port')

        custom = dict(key='custom', name='Custom', di='f00102aa', bytes=3, decimals=2,
                      signed=True, scale=2, offset=1, unit='V')
        start([ENERGY, VOLTAGE, custom], trial=True)
        echo = meter.expect('00010000')
        good = reply('00010000', '12345678')
        meter.send(b'noise\x68' + echo + reply('00010000', '00000001', address='7') +
                   reply('02010100', '2222') + good[:-2] + b'\0\x16' + b'\xfe\xfe' + good[:6])
        time.sleep(.025)
        meter.send(good[6:])
        meter.expect('02010100')
        meter.send(reply('02010100', '2203'))
        meter.expect('f00102aa')
        meter.send(reply('f00102aa', '801234'))
        state = rt.wait('meter', lambda s: s['phase'] != 'running')
        assert state['phase'] == 'trial_success' and not state['connectedChannels'], state
        rows = state['data']['channels']
        assert [p['value'] for p in rows] == [123456.78, 220.3, -23.68], rows
        assert [p['unit'] for p in rows] == ['kWh', 'V', 'V']
        assert all(p['quality'] == 'good' and not p['writable'] and p['timestampMs'] > 0 for p in rows)
        assert rows[0]['timestampMs'] < rows[2]['timestampMs'] and rows[0]['ageMs'] > 0
        print('PASS fragmented replies, echoes, foreign address/DI, CS recovery, signed custom BCD and trial close')

        meter.reset()
        start([ENERGY, VOLTAGE], dict(cfg, preambleBytes=0))
        for error, expected in [(frame(0xd1, b'\x02'), '电表异常应答'), (None, '设备响应超时'),
                                (good[:-2] + b'\0\x16', '电表响应校验失败'),
                                (reply('00010000', 'aa123456'), '电表 BCD 数据无效')]:
            meter.expect('00010000', 0)
            if error:
                meter.send(error)
            meter.expect('02010100', 0)
            meter.send(reply('02010100', '2314'))
            state = rt.wait('meter', lambda s: (s.get('data') or {}).get('channels', [{}])[0].get('status') == expected)
            a, b = state['data']['channels']
            assert not state['data']['ok'] and a['quality'] == 'bad' and a['value'] is None
            assert b['quality'] == 'good' and b['value'] == 231.4
            if expected == '电表异常应答':
                assert a['exceptionCode'] == 2
        meter.expect('00010000', 0)
        meter.send(good)
        meter.expect('02010100', 0)
        meter.send(reply('02010100', '2300'))
        rt.wait('meter', lambda s: s['data'].get('ok'))
        result = rt.request('call', id='meter', tool='read_status', arguments={})
        assert [p['value'] for p in result['channels']] == [123456.78, 230]
        rt.request('call', id='meter', tool='modbus_write', arguments={}, expected=404)
        rt.request('stop', id='meter')
        assert not select.select([meter.master], [], [], .3)[0]
        print('PASS exceptions, timeouts, checksum and BCD errors isolated by point, recovery and stop')
    finally:
        rt.close()
        meter.close()


if __name__ == '__main__':
    main()
