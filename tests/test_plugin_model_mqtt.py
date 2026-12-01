#!/usr/bin/env python3
"""Model-wide MQTT reports and platform control (docs/94 §15) through real runtime instances: dial-in meters
behind fake DTUs, an MQTT device and a plain-TCP fake broker on loopback."""
import argparse, json, os, pathlib, socket, struct, subprocess, sys, tempfile, threading, time

ROOT = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
from test_plugin_dialin import Dtu, free_port   # noqa: E402

def remaining(sock):
    mult, value = 1, 0
    while True:
        b = sock.recv(1)
        if not b: raise EOFError
        value += (b[0] & 127) * mult; mult *= 128
        if not b[0] & 128: return value
def read_packet(sock):
    h = sock.recv(1)
    if not h: raise EOFError
    n = remaining(sock); body = b''
    while len(body) < n:
        chunk = sock.recv(n - len(body))
        if not chunk: raise EOFError
        body += chunk
    return h[0], body
def packet(h, body):
    n, out = len(body), bytearray()
    while True:
        b = n % 128; n //= 128; out.append(b | (128 if n else 0))
        if not n: break
    return bytes([h]) + bytes(out) + body
def mstr(b): return struct.pack('!H', len(b)) + b

class Broker(threading.Thread):
    """Plain MQTT 3.1.1: CONNACK, SUBACK, PUBACK for QoS 1; records what the gateway publishes."""
    def __init__(self):
        super().__init__(daemon=True)
        self.listener = socket.socket(); self.listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.listener.bind(('127.0.0.1', 0)); self.listener.listen(); self.port = self.listener.getsockname()[1]
        self.published, self.subscribed, self.conn, self.lock = [], [], None, threading.Lock(); self.start()
    def run(self):
        while True:
            try: conn, _ = self.listener.accept()
            except OSError: return
            self.conn = conn; self.accepted = getattr(self, 'accepted', 0) + 1
            try:
                while True:
                    h, body = read_packet(conn); kind = h >> 4
                    if kind == 1: conn.sendall(b'\x20\x02\x00\x00')
                    elif kind == 8:
                        pid, off, granted = body[:2], 2, b''
                        while off < len(body):
                            n = struct.unpack('!H', body[off:off + 2])[0]; self.subscribed.append(body[off + 2:off + 2 + n].decode()); off += 2 + n; granted += bytes([min(body[off], 1)]); off += 1
                        conn.sendall(packet(0x90, pid + granted))
                    elif kind == 3:
                        qos = (h >> 1) & 3; n = struct.unpack('!H', body[:2])[0]; topic = body[2:2 + n].decode(); off = 2 + n
                        if qos: pid = body[off:off + 2]; off += 2; conn.sendall(packet(0x40, pid))
                        with self.lock: self.published.append((time.monotonic(), topic, body[off:]))
                    elif kind == 12: conn.sendall(b'\xd0\x00')
                    elif kind == 14: break
            except (OSError, EOFError): pass
    def burst(self, commands):   # many commands in one write, so the gateway reads them back to back
        self.conn.sendall(b''.join(packet(0x30, mstr(t.encode()) + json.dumps(p).encode()) for t, p in commands))
    def command(self, topic, payload):
        self.conn.sendall(packet(0x30, mstr(topic.encode()) + json.dumps(payload).encode()))
    def on(self, topic):
        with self.lock: return [(t, json.loads(p)) for t, tp, p in self.published if tp == topic]
    def close(self):
        try: self.listener.close()
        except OSError: pass
        if self.conn:
            try: self.conn.close()
            except OSError: pass

METER = dict(protocol='modbus-dialin', points=[dict(key='temp', name='Temperature', function=3, address=0, type='int16', scale=0.1),
                                               dict(key='setpoint', name='Setpoint', function=3, address=10, type='uint16', writable=True)])

def main():
    parser = argparse.ArgumentParser(); parser.add_argument('--fixture', type=pathlib.Path, default=ROOT / 'tests/plugin_runtime_fixture')
    args = parser.parse_args(); results = []
    home = tempfile.mkdtemp(prefix='model-mqtt-home-')
    process = subprocess.Popen([str(args.fixture)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, env=dict(os.environ, GW_PLUGIN_HOME=home))
    dtus, broker, gw = [], Broker(), socket.gethostname()
    def request(action, **fields):
        process.stdin.write(json.dumps(dict(action=action, **fields)) + '\n'); process.stdin.flush()
        line = process.stdout.readline(); assert line, (action, process.poll()); return json.loads(line)
    def wait(condition, timeout=10, what=''):
        until = time.monotonic() + timeout
        while time.monotonic() < until:
            try:
                value = condition()
                if value: return value
            except (KeyError, IndexError, TypeError, StopIteration): pass
            time.sleep(.05)
        raise AssertionError('timed out: ' + what)
    def meter(ident, port, reg, unit):
        config = dict(unitId=unit, pollInterval=0.5, timeoutMs=500, channels=dict(device=dict(transport='dialin', port=port, registration=reg)))
        return request('start', id=ident, plugin='meter-model', version='1.0.0', name='Meter ' + ident, native=METER, config=config, trial=False,
                       tools=[dict(name='read_status'), dict(name='modbus_write')])
    def status(ident): return request('call', id=ident, tool='read_status', arguments={})['result']
    def passed(name): results.append(name); print('PASS ' + name, flush=True)
    try:
        port = free_port(); memory = {1: dict(hr={0: 211, 10: 40}, coils={}), 2: dict(hr={0: 222, 10: 41}, coils={})}, {1: dict(hr={0: 233, 10: 42}, coils={})}
        for ident, reg, unit in [('a1', 'DEV-0001', 1), ('a2', 'DEV-0001', 2), ('b1', 'DEV-0002', 1)]: assert meter(ident, port, reg, unit)['status'] == 0
        dtus += [Dtu(port, b'DEV-0001', memory[0]), Dtu(port, b'DEV-0002', memory[1])]
        wait(lambda: all(request('inspect', id=i)['result']['data']['ok'] for i in ('a1', 'a2', 'b1')), what='meters read')
        report = dict(key='all', name='All meters', model='meter-model', points=['temp'], topic='plant/${gateway}/${registration}/${unit}/data', qos=1, interval=2,
                      template='{"device": "${device}", "reg": "${registration}", "unit": ${unit}, "temp": ${temp}}')
        control = dict(key='set', name='Setpoint', model='meter-model', point='setpoint', topic='plant/${gateway}/${registration}/${unit}/set', valuePath='value',
                       devicePaths=dict(registration='dtu',unit='slave'),
                       min=0, max=100, replyTopic='plant/${gateway}/${registration}/${unit}/reply', replyQos=1,
                       replyTemplate='{"id": "${id}", "result": "${result}", "reason": "${reason}", "device": "${device}", "unit": ${unit}, "readback": ${readback}}')
        config = dict(transportSecurity='none', channels=dict(device=dict(transport='tcp', host='127.0.0.1', port=broker.port)), keepAlive=30, timeoutMs=3000,
                      reconnectMinMs=200, reconnectMaxMs=1000, reports=[report], controls=[control])
        uplink = dict(protocol='mqtt-client', subscriptions=[], publications=[dict(key='manual', name='Manual', topic='plant/manual', qos=1)])
        assert request('start', id='uplink', plugin='uplink', version='1.0.0', native=uplink, config=config, trial=False, tools=[dict(name='read_status')])['status'] == 0
        topic = lambda reg, unit, leaf: 'plant/%s/%s/%d/%s' % (gw, reg, unit, leaf)
        wait(lambda: all(broker.on(topic(r, u, 'data')) for r, u in [('DEV-0001', 1), ('DEV-0001', 2), ('DEV-0002', 1)]), what='a message per device')
        first = broker.on(topic('DEV-0001', 2, 'data'))[0][1]; temp = first.pop('temp')
        assert first == {'device': 'Meter a2', 'reg': 'DEV-0001', 'unit': 2} and abs(temp - 22.2) < 1e-9, (first, temp)
        assert broker.subscribed == ['plant/%s/+/+/set' % gw], broker.subscribed
        time.sleep(4.5)
        times = {k: [t for t, _ in broker.on(topic(*k, 'data'))] for k in [('DEV-0001', 1), ('DEV-0001', 2), ('DEV-0002', 1)]}
        assert all(len(v) >= 2 for v in times.values()), times
        assert all(1.5 < b - a < 2.6 for v in times.values() for a, b in zip(v, v[1:])), times
        firsts = sorted(v[0] for v in times.values()); assert firsts[-1] - firsts[0] > 0.3, 'staggered over the interval'
        rule = wait(lambda: status('uplink')['reports'][0] if status('uplink')['reports'][0]['devices'] == 3 else None, what='rule status')
        assert rule['model'] == 'meter-model' and rule['online'] == 3 and rule['sent'] >= 6, rule
        passed('One model rule sends one message per device, in its own topic, staggered over the interval')

        memory[1][2] = dict(hr={0: 244, 10: 43}, coils={})
        assert meter('b2', port, 'DEV-0002', 2)['status'] == 0
        wait(lambda: broker.on(topic('DEV-0002', 2, 'data')), timeout=10, what='a new device joins')
        request('remove', id='a1'); time.sleep(.5); before = len(broker.on(topic('DEV-0001', 1, 'data'))); time.sleep(4.5)
        assert len(broker.on(topic('DEV-0001', 1, 'data'))) == before, 'a removed device stops'
        passed('Devices joining or leaving the model are followed without touching the rule')

        broker.command(topic('DEV-0002', 1, 'set'), {'id': 'c1', 'value': 55, 'dtu':'DEV-0002', 'slave':'01'})
        reply = wait(lambda: broker.on(topic('DEV-0002', 1, 'reply'))[-1][1], what='ok reply')
        assert reply['id'] == 'c1' and reply['result'] == 'ok' and reply['device'] == 'Meter b1' and reply['unit'] == 1, reply
        assert any(f[0] == 1 and f[1] == 6 and f[2:6] == bytes.fromhex('000a0037') for f in dtus[1].requests), 'unit 1 of DEV-0002 written'
        broker.command(topic('DEV-9999', 1, 'set'), {'id': 'c2', 'value': 50})
        reply = wait(lambda: broker.on(topic('DEV-9999', 1, 'reply'))[-1][1], what='unknown device reply')
        assert reply['result'] == 'rejected' and reply['reason'] == '没有这台设备' and reply['unit'] == 1, reply
        broker.command(topic('DEV-0002', 2, 'set'), {'id': 'c3', 'value': 500})
        reply = wait(lambda: broker.on(topic('DEV-0002', 2, 'reply'))[-1][1], what='range reply')
        assert reply['result'] == 'rejected' and '超出允许范围' in reply['reason'], reply
        log = status('uplink')['controls']['log']; assert any(e.get('device') == 'Meter b1' and e['result'] == 'ok' for e in log), log
        passed('A model control finds the device from the topic (registration and unit), writes it and replies on its own topic')

        def write_count():
            return sum(frame[1] in (5,6,15,16) for dtu in dtus for frame in dtu.requests)
        before=write_count()
        for ident,fields in [('conflicting-unit',{'slave':99}),('conflicting-registration',{'dtu':'UNKNOWN'})]:
            broker.command(topic('DEV-0002',1,'set'),dict(id=ident,value=50,**fields))
            receipt=wait(lambda:next((p for _,p in broker.on(topic('DEV-0002',1,'reply')) if p['id']==ident),None),
                         what='conflict receipt on the original topic')
            assert receipt['result']=='rejected' and '设备标识' in receipt['reason'],receipt
        assert write_count()==before
        hex_port=free_port()
        assert meter('hex-meter',hex_port,'hex:AA 01',1)['status']==0
        dtus.append(Dtu(hex_port,bytes.fromhex('AA01'),{1:dict(hr={0:210,10:40},coils={})}))
        wait(lambda:request('inspect',id='hex-meter')['result']['data']['ok'],what='hex meter ready')
        broker.command(topic('aa 01',1,'set'),{'id':'hex-spelling','dtu':'AA01','slave':1,'value':55})
        receipt=wait(lambda:next((p for _,p in broker.on(topic('AA01',1,'reply')) if p['id']=='hex-spelling'),None),
                     what='equivalent hex registration')
        assert receipt['result']=='ok' and receipt['device']=='Meter hex-meter',receipt
        passed('Topic and body identifiers must agree before routing; equivalent numeric unit spellings agree')

        request('remove', id='uplink')
        by_field = dict(control, key='byfield', topic='plant/${gateway}/set', devicePaths=dict(registration='dtu', unit='slave'), replyTopic='plant/${gateway}/reply',
                        replyTemplate='{"id": "${id}", "result": "${result}", "reason": "${reason}"}')
        assert request('start', id='uplink2', plugin='uplink', version='1.0.0', native=uplink, config=dict(config, reports=[], controls=[by_field]), trial=False, tools=[dict(name='read_status')])['status'] == 0
        wait(lambda: 'plant/%s/set' % gw in broker.subscribed, what='second subscription')
        time.sleep(.3)
        reply_topic = 'plant/%s/reply' % gw
        broker.command('plant/%s/set' % gw, {'id': 'f1', 'dtu': 'DEV-0002', 'slave': 2, 'value': 66})
        wait(lambda: any(p['id'] == 'f1' and p['result'] == 'ok' for _, p in broker.on(reply_topic)), what='field-addressed ok')
        broker.command('plant/%s/set' % gw, {'id': 'f2', 'dtu': 'DEV-0002', 'value': 66})
        wait(lambda: any(p['id'] == 'f2' and p['reason'] == '这个注册包下有多台设备，请同时给出站号' for _, p in broker.on(reply_topic)), what='ambiguous')
        broker.command('plant/%s/set' % gw, {'id': 'f3', 'value': 66})
        wait(lambda: any(p['id'] == 'f3' and p['reason'] == '命令里没有设备标识' for _, p in broker.on(reply_topic)), what='no identity')
        passed('A model control can find the device from message fields; an ambiguous or missing identity is refused')

        # More commands at once than the receive queue holds (32 KiB): the connection stays up and every
        # command is answered, busy ones included, in replies that wait for room in flight.
        accepted = broker.accepted; targets = [('DEV-0002', 1), ('DEV-0002', 2), ('DEV-0001', 2)]
        broker.burst([('plant/%s/set' % gw, {'id': 'b%d' % i, 'dtu': targets[i % 3][0], 'slave': targets[i % 3][1], 'value': 10 + i % 50}) for i in range(900)])
        answered = lambda: {p['id']: p['result'] for _, p in broker.on(reply_topic) if p['id'].startswith('b')}
        wait(lambda: len(answered()) == 900, timeout=30, what='every command of the burst answered')
        outcomes = set(answered().values()); controls = status('uplink2')['controls']
        assert outcomes <= {'ok', 'busy'} and 'ok' in outcomes and 'busy' in outcomes, outcomes
        assert broker.accepted == accepted and status('uplink2')['state'] == 'online', 'no reconnect'
        assert controls['droppedReplies'] == 0 and controls['received'] >= 900, controls
        passed('A burst of 900 commands (over 60 KiB) keeps the connection and gets 900 replies')
    finally:
        for d in dtus: d.close()
        broker.close()
        process.stdin.close(); process.wait(timeout=20)
    assert process.returncode == 0
    print(json.dumps(dict(status='passed', groups=len(results))))

if __name__ == '__main__': main()
