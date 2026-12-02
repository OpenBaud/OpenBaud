"""MQTT recovery across client connections, persistent sessions and owner restarts."""
import argparse
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time

from test_mqtt_broker import Client, Server
from test_plugin_modbus_server import Runtime, config as source_config
from test_plugin_modbus_write import Device, point, ready, start
from test_plugin_model_mqtt import Broker
from test_secure_mqtt import create_ca, issue, mqtt_string, packet, read_packet

ROOT = Path(__file__).resolve().parents[1]


def config(port):
    return dict(transportSecurity='none', keepAlive=30, timeoutMs=6000,
                reconnectMinMs=200, reconnectMaxMs=300,
                channels=dict(device=dict(transport='tcp', host='127.0.0.1', port=port)))


def start_uplink(rt, cfg, instance='uplink'):
    definition = dict(protocol='mqtt-client', subscriptions=[], publications=[
        dict(key='manual', name='Manual', topic='manual', qos=1)])
    rt.request('start', id=instance, plugin='fixture', native=definition,
               config=cfg, tools=[dict(name='read_status')])


def uplink(rt, cfg):
    start_uplink(rt, cfg)
    rt.wait('uplink', lambda s: s.get('data', {}).get('ok'))


def controls(fixture):
    plant, platform, rt = Device(), Broker(), Runtime(fixture)
    try:
        start(rt, plant, [point('word')], timeoutMs=5000)
        ready(rt)
        cfg = config(platform.port)
        rule = dict(key='write', name='Write', instanceId='collector', point='word',
                    topic='command', qos=1, valuePath='value', idPath='id',
                    timePath='ts', maxAgeSeconds=1, replyTopic='receipt', replyQos=1,
                    replyTemplate='{"id":"${id}","result":"${result}","value":${value},"ts":${timestamp}}')
        cfg['controls'] = [rule]
        uplink(rt, cfg)

        def send(command):
            before = len(platform.on('receipt'))
            platform.command('command', command)
            rt.wait('uplink', lambda _: len(platform.on('receipt')) > before)
            return platform.on('receipt')[before][1]

        command = dict(id='work-order', value=12, ts=int(time.time() * 1000))
        original = send(command)
        assert original['result'] == 'ok' and original['value'] == 12
        assert send(command) == original
        time.sleep(1.1)
        assert send(command) == original
        assert send(dict(command, id='never-seen'))['result'] == 'expired'
        assert len(plant.writes) == 1
        print('PASS expired retry returns original receipt, fresh ID still expires', flush=True)

        # A fresh process must recover the original result even if rule order changes.
        rt.close()
        rt = Runtime(fixture)
        start(rt, plant, [point('word')], timeoutMs=5000)
        ready(rt)
        cfg['controls'] = [dict(rule, key='spare', topic='other-command'), rule]
        uplink(rt, cfg)
        retry = dict(command, ts=int(time.time() * 1000), value=13)
        assert send(retry) == original and len(plant.writes) == 1
        assert send(dict(retry, id='new-order'))['result'] == 'ok' and len(plant.writes) == 2
        print('PASS owner restart and rule reorder preserve receipt and single device write', flush=True)

        # The simulated device performs this write but withholds its response.
        # Terminate only the fixture while the platform is waiting for a receipt.
        plant.mode = 'drop'
        pending = dict(id='interrupted', value=14, ts=int(time.time() * 1000))
        platform.command('command', pending)
        rt.wait('uplink', lambda _: len(plant.writes) == 3)
        rt.child.kill()
        rt.child.wait(timeout=5)
        rt.child.stdin.close()
        rt.child.stdout.close()
        rt.errors.close()
        rt = Runtime(fixture)
        start(rt, plant, [point('word')])
        ready(rt)
        uplink(rt, cfg)
        assert send(pending)['result'] == 'uncertain' and len(plant.writes) == 3
        print('PASS interrupted device write stays uncertain after process exit', flush=True)
    finally:
        rt.close()
        plant.close()
        platform.close()


def packet_receipts(fixture):
    with socket.socket() as listener:
        listener.bind(('127.0.0.1', 0))
        listener.listen()
        listener.settimeout(5)
        rt = Runtime(fixture)

        def connect():
            conn = listener.accept()[0]
            conn.settimeout(5)
            assert read_packet(conn)[0] == 0x10
            conn.sendall(packet(0x20, b'\x00\x00'))
            header, sub = read_packet(conn)
            assert header == 0x82
            conn.sendall(packet(0x90, sub[:2] + b'\x01'))
            rt.wait('meter', lambda s: s.get('data', {}).get('ok'))
            return conn

        def observe(conn, value):
            conn.sendall(packet(0x30, mqtt_string(b'state') + json.dumps({'v': value}).encode()))
            rt.wait('meter', lambda s: s['data']['channels'][0].get('value') == value)

        def publish_id(conn, topic):
            header, body = read_packet(conn)
            prefix = mqtt_string(topic)
            assert header == 0x32 and body.startswith(prefix)
            return body[len(prefix):len(prefix) + 2]

        try:
            definition = dict(protocol='mqtt-client',
                              subscriptions=[dict(key='state', name='State', topic='state', qos=1)],
                              publications=[dict(key=k, name=k, topic=k, qos=1) for k in ('manual', 'output')],
                              points=[dict(key='v', name='V', subscription='state', path='v', writable=True,
                                           publication='output', template='${value}', confirmSeconds=5)])
            rt.request('start', id='meter', plugin='fixture', native=definition,
                       config=config(listener.getsockname()[1]),
                       tools=[dict(name=k) for k in ('read_status', 'mqtt_write', 'mqtt_publish')])
            with connect() as first:
                observe(first, 9)
                rt.request('call', id='meter', tool='mqtt_publish', arguments=dict(key='manual', payload='status'))
                old_id = publish_id(first, b'manual')
            rt.wait('meter', lambda s: s['data']['lastPublish']['delivery'] == 'uncertain')
            with connect() as second:
                observe(second, 10)
                rt.request('call', id='meter', tool='mqtt_write', arguments=dict(values=[dict(key='v', value=11)]))
                new_id = publish_id(second, b'output')
                assert old_id == new_id
                observe(second, 11)
                state = rt.wait('meter', lambda s: s['data']['lastWrite']['delivery'] == 'device_confirmed')
                assert not state['data']['lastWrite']['values'][0]['brokerAcknowledged']
                second.sendall(packet(0x40, new_id))
                state = rt.wait('meter', lambda s: s['data']['lastWrite']['values'][0]['brokerAcknowledged'])['data']
                assert state['lastPublish']['delivery'] == 'uncertain'
                assert state['lastWrite']['delivery'] == 'device_confirmed'
            print('PASS reused packet ID and readback before PUBACK', flush=True)
        finally:
            rt.close()


def persistent_subscription(probe, cert, key, ca):
    broker = Server(probe, cert, key, ca, 'small')
    try:
        publisher = Client(broker, 'sensors')
        for i in range(6):
            publisher.publish(f'meters/{i}', bytes([i]), qos=1, retain=True, id=i + 1)
        first = Client(broker, 'dashboard', clean=False)
        first.subscribe(('meters/#', 1))
        first.message('meters/0', bytes([0]), qos=1, retain=True, ack=False)
        first.close(False)
        resumed = Client(broker, 'dashboard', clean=False)
        assert resumed.connack == (0x20, b'\x01\x00')
        for i in range(6):
            head, body = resumed.receive()
            prefix = mqtt_string(f'meters/{i}'.encode())
            assert head & ~8 == 0x33 and body.startswith(prefix) and body[len(prefix)+2:] == bytes([i])
            resumed.send(0x40, body[len(prefix):len(prefix)+2])
        resumed.none()
        print('PASS persistent subscriber receives all six retained topics without resubscribing', flush=True)
    finally:
        broker.close()


def retained_inflight(fixture):
    """A disconnect between out-of-order ACKs must not leave the older snapshot last."""
    with socket.socket() as listener:
        listener.bind(('127.0.0.1', 0))
        listener.listen()
        listener.settimeout(5)
        rt = Runtime(fixture)
        try:
            cfg = config(listener.getsockname()[1])
            cfg['reports'] = [dict(key=k, name=k, instanceId='source', points=['value'], qos=1,
                                   retain=True, topic='snapshot', interval=60, template=k)
                              for k in ('older', 'newer')]
            start_uplink(rt, cfg, 'overlap')
            for attempt in range(2):
                with listener.accept()[0] as conn:
                    conn.settimeout(5)
                    assert read_packet(conn)[0] == 0x10
                    conn.sendall(packet(0x20, b'\x00\x00'))
                    for value in (b'older', b'newer'):
                        head, body = read_packet(conn)
                        prefix = mqtt_string(b'snapshot')
                        assert head == 0x33 and body.startswith(prefix) and body[len(prefix)+2:] == value
                        if attempt == 1 or value == b'newer':
                            conn.sendall(packet(0x40, body[len(prefix):len(prefix)+2]))
                    remaining, acknowledged = (2, 1) if attempt == 0 else (0, 3)
                    rt.wait('overlap', lambda s: s['data']['spool']['messages'] == remaining
                            and s['data']['publishesAcknowledged'] == acknowledged)
            print('PASS reconnect replays overlapping retained snapshots oldest first', flush=True)
        finally:
            rt.close()


def retained_history(args, cert, key, ca, home):
    spool = home / 'spool' / 'uplink'
    spool.mkdir(parents=True, exist_ok=True)
    subprocess.run([args.seed, spool, '45', 'retain'], check=True)
    broker = Server(args.probe, cert, key, ca)
    rt = Runtime(args.fixture)
    try:
        rt.start('source', source_config())
        rt.ready('source')
        rt.set('source', [dict(key='value', value=22)])
        cfg = config(broker.port)
        cfg.update(transportSecurity='tls', serverName='localhost', caCertificate=ca.read_text(),
                   username='test-user', password='test-password', spoolMb=8)
        cfg['reports'] = [dict(key='meter', name='Meter', instanceId='source', points=['value'],
                               topic='bench/data', qos=1, retain=True, interval=60, template='{"value":${value}}')]
        watching = Client(broker, 'watching')
        watching.subscribe(('bench/data', 0))
        uplink(rt, cfg)
        prefix = mqtt_string(b'bench/data')
        values = []
        for _ in range(46):
            head, body = watching.receive()
            assert head == 0x30 and body.startswith(prefix)
            values.append(json.loads(body[len(prefix):])['value'])
        assert values == [123] * 45 + [22], values
        rt.wait('uplink', lambda s: s['data']['spool']['messages'] == 0)
        late = Client(broker, 'late')
        late.subscribe(('bench/data', 0))
        late.message('bench/data', b'{"value":22}', retain=True)
        print('PASS all 45 historical reports arrive before current retained value 22', flush=True)
    finally:
        rt.close()
        broker.close()


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--fixture', type=Path, default=ROOT / 'tests/plugin_runtime_fixture')
    parser.add_argument('--probe', type=Path, default=ROOT / 'tools/mqtt_broker_probe')
    parser.add_argument('--seed', type=Path, default=ROOT / 'tests/bench_mqtt_spool_seed')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        home = Path(directory)
        os.environ['GW_PLUGIN_HOME'] = directory
        controls(args.fixture)
        packet_receipts(args.fixture)
        retained_inflight(args.fixture)
        ca, ca_key = create_ca(home, 'recovery')
        cert, key = issue(home, 'localhost', ca, ca_key)
        persistent_subscription(args.probe, cert, key, ca)
        retained_history(args, cert, key, ca, home)
