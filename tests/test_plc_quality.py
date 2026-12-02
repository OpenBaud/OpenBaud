"""Check partial PLC scans and write readback through the native runtime."""
import argparse
from contextlib import closing, contextmanager
from pathlib import Path
from math import isclose
import struct

import test_plugin_mc as mc
import test_plugin_s7 as s7
from test_plugin_modbus_server import Client, config as server_config, mapping


@contextmanager
def running(fixture, driver, points, poll=0.1):
    with closing(driver.PLC()) as plc, closing(mc.Runtime(fixture)) as runtime:
        name = 's7' if driver is s7 else 'mc'
        runtime.request('start', id=name, plugin=name, native=driver.definition(points),
                        config=driver.config(plc.port, poll=poll, timeout=2000),
                        tools=[{'name': 'read_status'}, {'name': name + '_write'}])
        yield runtime, plc, name


def wait(runtime, name, condition):
    return runtime.wait(name, lambda s: s.get('data') and condition(s['data']))['data']


def write(runtime, name, key, value, expected=0):
    return runtime.request('call', id=name, tool=name + '_write', expected=expected,
                           arguments={'values': [{'key': key, 'value': value}]})


def channels(data):
    return {row['key']: row for row in data['channels']}


def address(driver, offset):
    return f'DB1.DBW{offset}' if driver is s7 else f'D{offset}'


def put_word(driver, plc, offset, value):
    if driver is s7:
        plc.put(offset, struct.pack('>H', value))
    else:
        plc.words(offset, value)


def test_refusal(fixture, driver):
    offsets = [0, 10, 20]
    points = [driver.point(f'p{i}', address(driver, i)) for i in reversed(offsets)]
    with running(fixture, driver, points) as (rt, plc, name):
        previous = wait(rt, name, lambda d: d['ok'])
        for sequence, refused in enumerate(([10], [0], [20], offsets), start=1):
            for i in offsets:
                put_word(driver, plc, i, sequence * 100 + i)
            plc.read_modes = dict.fromkeys(refused, 'item' if driver is s7 else 'end')
            # Use consecutive completed scans so switching modes between batches is harmless.
            state = wait(rt, name, lambda d: d['cycles'] >= previous['cycles'] + 3)
            assert state['state'] == 'connected' and not state['ok'], state
            code = state['plcErrorCode'] if driver is s7 else state['endCode']
            assert code == (5 if driver is s7 else 0xc051), state
            current = channels(state)
            for i in offsets:
                row = current[f'p{i}']
                assert (row['quality'], row['value']) == (
                    ('bad', None) if i in refused else ('good', sequence * 100 + i)), row
                assert row['revision'] == state['cycles'], row
            if refused == [10]:
                write(rt, name, 'p10', 123, expected=409)
                write(rt, name, 'p0', 123)
                wait(rt, name, lambda d: d.get('lastWrite', {}).get('delivery') == 'plc_acknowledged'
                     and channels(d)['p0']['value'] == 123)
            previous = state
        write(rt, name, 'p0', 123, expected=409)
        plc.read_modes = {}
        restored = wait(rt, name, lambda d: d['ok'])
        assert [channels(restored)[f'p{i}']['value'] for i in offsets] == [400, 410, 420]
        assert len(plc.clients) == 1


def test_queued_before_refusal(fixture, driver):
    points = [driver.point('first', address(driver, 0)), driver.point('target', address(driver, 10))]
    with running(fixture, driver, points) as (rt, plc, name):
        wait(rt, name, lambda d: d['ok'])
        plc.read_modes = {0: 'hold', 10: 'item' if driver is s7 else 'end'}
        try:
            assert plc.read_held.wait(3)
            assert write(rt, name, 'target', 123)['delivery'] == 'queued'
        finally:
            plc.hold.set()
        state = wait(rt, name, lambda d: d.get('lastWrite', {}).get('delivery') == 'not_sent')
        assert channels(state)['target']['quality'] == 'bad'
        assert channels(state)['first']['quality'] == 'good'
        plc.read_modes = {}
        wait(rt, name, lambda d: d['ok'])
        assert not plc.writes()


def test_nonfinite(fixture, driver):
    offset = 4 if driver is s7 else 2
    points = [driver.point('sensor', 'DB1.DBD0' if driver is s7 else 'D0', 'float32'),
              driver.point('counter', address(driver, offset))]
    with running(fixture, driver, points) as (rt, plc, name):
        wait(rt, name, lambda d: d['ok'])
        for count, value in enumerate((float('nan'), float('inf'), -float('inf'), 3.5), start=1):
            if driver is s7:
                plc.put(0, struct.pack('>f', value))
            else:
                plc.words(0, *struct.unpack('<HH', struct.pack('<f', value)))
            put_word(driver, plc, offset, count)
            state = wait(rt, name, lambda d: channels(d)['counter']['value'] == count)
            sensor, counter = channels(state)['sensor'], channels(state)['counter']
            assert state['readBatches'] == 1 and state['state'] == 'connected'
            assert counter['quality'] == 'good' and counter['revision'] == sensor['revision']
            assert sensor['timestampMs'] == counter['timestampMs'] > 0
            if count < 4:
                assert not state['ok'] and (sensor['quality'], sensor['value']) == ('bad', None)
            else:
                assert state['ok'] and (sensor['quality'], sensor['value']) == ('good', 3.5)
        assert len(plc.clients) == 1


def test_s7_bit_aliases(fixture):
    points = [s7.point('target', 'DB1.DBX0.0', 'bool'), s7.point('alias', 'DB1.DBX0.0', 'bool'),
              s7.point('neighbor', 'DB1.DBX0.7', 'bool'), s7.point('byte', 'DB1.DBB0', 'uint8')]
    with running(fixture, s7, points) as (rt, plc, name):
        plc.put(0, b'\x80')
        wait(rt, name, lambda d: channels(d)['neighbor']['value'] is True)
        mirror = server_config()
        point = mapping('neighbor', area='discrete', type='bool', initial=0, writable=False)
        point.update(source='instance', sourceInstance=name, sourceKey='neighbor', maxAgeMs=20000)
        mirror['mappings'] = [point]
        rt.start('mirror', mirror)
        rt.ready('mirror')
        with closing(Client(mirror['port'])) as client:
            read_bit = bytes.fromhex('0200000001')
            client.call(read_bit, bytes.fromhex('020101'))
            for key, value in [('target', True), ('byte', 0)]:
                plc.hold.clear()
                plc.write_mode = 'hold'
                try:
                    write(rt, name, key, value)
                    state = wait(rt, name, lambda d: d.get('lastWrite', {}).get('delivery') == 'pending_response')
                    rows = channels(state)
                    for alias in ('target', 'alias', 'byte'):
                        assert (rows[alias]['quality'], rows[alias]['value']) == ('stale', None)
                    if key == 'target':
                        assert (rows['neighbor']['quality'], rows['neighbor']['value']) == ('good', True)
                        client.call(read_bit, bytes.fromhex('020101'))
                    else:
                        assert (rows['neighbor']['quality'], rows['neighbor']['value']) == ('stale', None)
                        client.call(read_bit, bytes.fromhex('8204'))
                finally:
                    plc.hold.set()
                wait(rt, name, lambda d: d['lastWrite']['delivery'] == 'plc_acknowledged'
                     and channels(d)[key]['value'] == value)
            client.call(read_bit, bytes.fromhex('020100'))


def test_mc_scaled_write(fixture):
    with running(fixture, mc, [mc.point('scaled', 'D0', scale=0.1)]) as (rt, plc, name):
        wait(rt, name, lambda d: d['ok'])
        write(rt, name, 'scaled', 0.35, expected=400)
        write(rt, name, 'scaled', 6553.6, expected=400)
        write(rt, name, 'scaled', 0.3)
        wait(rt, name, lambda d: d.get('lastWrite', {}).get('delivery') == 'plc_acknowledged'
             and channels(d)['scaled']['quality'] == 'good' and isclose(channels(d)['scaled']['value'], 0.3))
        assert [r['payload'] for r in plc.writes()] == ['0300']


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('protocol', choices=('s7', 'mc'))
    parser.add_argument('--fixture', type=Path, default=Path(__file__).with_name('plugin_runtime_fixture'))
    args = parser.parse_args()
    fixture = args.fixture.resolve()
    driver = s7 if args.protocol == 's7' else mc
    test_refusal(fixture, driver)
    test_queued_before_refusal(fixture, driver)
    test_nonfinite(fixture, driver)
    if driver is s7:
        test_s7_bit_aliases(fixture)
    else:
        test_mc_scaled_write(fixture)
    print(f'PASS {args.protocol}: isolated read refusals, non-finite samples, recovery and write readback')
