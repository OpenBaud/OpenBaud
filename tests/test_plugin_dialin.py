#!/usr/bin/env python3
"""Modbus RTU dial-in (docs/94) through real runtime instances and fake DTUs on loopback."""
import argparse, json, os, pathlib, socket, struct, subprocess, tempfile, threading, time

ROOT = pathlib.Path(__file__).resolve().parents[1]
ACK = bytes.fromhex('52 41 01 00 41 18')

def crc(b):
    c = 0xFFFF
    for x in b:
        c ^= x
        for _ in range(8): c = (c >> 1) ^ 0xA001 if c & 1 else c >> 1
    return c
def rtu(b): c = crc(b); return bytes(b) + bytes([c & 0xFF, c >> 8])
def free_port():
    with socket.socket() as s: s.bind(('127.0.0.1', 0)); return s.getsockname()[1]

class Dtu(threading.Thread):
    """One DTU: registers, then answers as every unit in `units` ({unit: {'hr': {addr: value}, 'coils': {addr: 0/1}}})."""
    def __init__(self, port, reg, units, *, heartbeat=b'', after_reg=b'', split=False, silent=(), exception=None, late=None, corrupt=False):
        super().__init__(daemon=True)
        self.port, self.reg, self.units, self.heartbeat, self.after_reg, self.split = port, reg, units, heartbeat, after_reg, split
        self.silent, self.exception, self.late, self.corrupt = set(silent), exception, late, corrupt
        self.requests, self.ack, self.closed, self.stop = [], None, threading.Event(), False
        until = time.monotonic() + 5
        while True:   # the port opens right after the device starts; a real DTU retries the same way
            try: self.sock = socket.create_connection(('127.0.0.1', port), timeout=5); break
            except ConnectionRefusedError:
                if time.monotonic() > until: raise
                time.sleep(.05)
        self.start()
    def run(self):
        s = self.sock
        try:
            if self.split:
                for b in self.reg: s.sendall(bytes([b])); time.sleep(.01)
            else: s.sendall(self.reg + self.after_reg)
            self.ack = b''
            while len(self.ack) < 6:
                chunk = s.recv(6 - len(self.ack))
                if not chunk: raise ConnectionError
                self.ack += chunk
            buf = b''
            while not self.stop:
                try: chunk = s.recv(512)
                except socket.timeout: continue
                if not chunk: break
                buf += chunk
                while len(buf) >= 8:
                    unit, fc = buf[0], buf[1]
                    size = 9 + buf[6] if fc in (15, 16) else 8
                    if len(buf) < size: break
                    frame, buf = buf[:size], buf[size:]
                    assert crc(frame[:-2]) == frame[-2] | frame[-1] << 8, frame.hex()
                    self.requests.append(frame)
                    reply = self.answer(frame)
                    if reply is None: continue
                    if self.heartbeat: s.sendall(self.heartbeat)
                    if self.corrupt: reply = reply[:-1] + bytes([reply[-1] ^ 0xFF])
                    s.sendall(reply)
        except OSError: pass
        finally: self.closed.set()
    def answer(self, f):
        unit, fc = f[0], f[1]
        if unit in self.silent:
            if self.late is not None:   # answer only after the gateway gave up
                threading.Timer(self.late, lambda: self.sock.sendall(rtu([unit, fc | 0x80, 4]))).start()
            return None
        if self.exception and (unit, fc) == self.exception[:2]: return rtu([unit, fc | 0x80, self.exception[2]])
        mem = self.units[unit]
        address, qty = struct.unpack('>HH', f[2:6])
        if fc == 3 or fc == 4:
            data = b''.join(struct.pack('>H', mem['hr'].get(address + i, 0)) for i in range(qty))
            return rtu(bytes([unit, fc, len(data)]) + data)
        if fc in (1, 2):
            bits = [mem['coils'].get(address + i, 0) for i in range(qty)]
            data = bytes(sum(bits[i * 8 + j] << j for j in range(8) if i * 8 + j < qty) for i in range((qty + 7) // 8))
            return rtu(bytes([unit, fc, len(data)]) + data)
        if fc == 5: mem['coils'][address] = 1 if f[4] == 0xFF else 0; return f
        if fc == 6: mem['hr'][address] = struct.unpack('>H', f[4:6])[0]; return f
        if fc == 16:
            for i in range(qty): mem['hr'][address + i] = struct.unpack('>H', f[7 + 2 * i:9 + 2 * i])[0]
            return rtu(f[:6])
        if fc == 15:
            for i in range(qty): mem['coils'][address + i] = f[7 + i // 8] >> (i % 8) & 1
            return rtu(f[:6])
    def close(self):
        self.stop = True
        try: self.sock.shutdown(socket.SHUT_RDWR)
        except OSError: pass
        self.sock.close()

POINTS = [dict(key='temp', name='Temperature', function=3, address=0, type='int16', scale=0.1, unit='°C'),
          dict(key='energy', name='Energy', function=3, address=1, type='uint32', byteOrder='ABCD', unit='kWh'),
          dict(key='setpoint', name='Setpoint', function=3, address=10, type='uint16', writable=True),
          dict(key='run', name='Running', function=1, address=0, type='bool', writable=True)]
DEFINITION = dict(protocol='modbus-dialin', points=POINTS)

def main():
    parser = argparse.ArgumentParser(); parser.add_argument('--fixture', type=pathlib.Path, default=ROOT / 'tests/plugin_runtime_fixture')
    args = parser.parse_args(); results = []
    home = tempfile.mkdtemp(prefix='dialin-home-')
    process = subprocess.Popen([str(args.fixture)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, env=dict(os.environ, GW_PLUGIN_HOME=home))
    dtus = []
    def request(action, **fields):
        process.stdin.write(json.dumps(dict(action=action, **fields)) + '\n'); process.stdin.flush()
        line = process.stdout.readline(); assert line, (action, process.poll()); return json.loads(line)
    def wait(ident, condition, timeout=8):
        until = time.monotonic() + timeout; last = {}
        while time.monotonic() < until:
            reply = request('inspect', id=ident); assert reply['status'] == 0, reply; last = reply['result']
            try:
                if condition(last): return last
            except (KeyError, TypeError, StopIteration): pass
            time.sleep(.025)
        raise AssertionError(json.dumps(last, ensure_ascii=False)[:1500])
    def start(ident, port, reg='DEV-0001', unit=1, poll=0.3, timeout=400, heartbeat=None, trial=False, definition=DEFINITION):
        device = dict(transport='dialin', port=port, registration=reg)
        if heartbeat is not None: device['heartbeat'] = heartbeat
        config = dict(unitId=unit, pollInterval=poll, timeoutMs=timeout, channels=dict(device=device))
        return request('start', id=ident, plugin='dialin-meter', version='1.0.0', native=definition, config=config, trial=trial,
                       tools=[dict(name='read_status'), dict(name='modbus_write')])
    def dtu(*a, **k): d = Dtu(*a, **k); dtus.append(d); return d
    def value(state, key): return next(c for c in state['data']['channels'] if c['key'] == key)
    def conn(state): return state['data']['connection']
    def refused(port, wait=3):   # a removed device's port closes once the engine has handled it
        until = time.monotonic() + wait
        while True:
            try: socket.create_connection(('127.0.0.1', port), timeout=1).close()
            except OSError: return True
            if time.monotonic() > until: return False
            time.sleep(.05)
    def passed(name): results.append(name); print('PASS ' + name, flush=True)
    try:
        port = free_port()
        meter = {1: dict(hr={0: 215, 1: 0x0001, 2: 0x0002, 10: 40}, coils={0: 1})}
        assert start('trial', port, trial=True)['status'] == 0
        state = wait('trial', lambda s: s['phase'] == 'trial_success'); assert refused(port)
        request('remove', id='trial'); passed('Trial checks the settings without binding the port')

        assert start('meter', port)['status'] == 0
        state = wait('meter', lambda s: conn(s)['state'] == 'never' and s['error'] == '等待设备连入（端口 %d）' % port)
        assert value(state, 'temp')['value'] is None
        d = dtu(port, b'DEV-0001', meter)
        state = wait('meter', lambda s: s['data']['ok'] and value(s, 'temp')['value'] == 21.5)
        assert d.ack == ACK and value(state, 'energy')['value'] == 65538 and value(state, 'run')['value'] is True
        assert conn(state)['state'] == 'online' and conn(state)['peer'].startswith('127.0.0.1:') and state['error'] == ''
        assert [f[:6].hex() for f in d.requests[:3]] == ['010300000003', '0103000a0001', '010100000001'], 'contiguous points share one read'
        passed('A registered device gets the fixed acknowledgement and is polled with merged reads')

        meter[1]['hr'][0] = 230
        reply = request('call', id='meter', tool='modbus_write', arguments=dict(values=[dict(key='setpoint', value=55)]))
        assert reply['status'] == 0 and reply['result']['accepted'], reply
        state = wait('meter', lambda s: s['data']['lastWrite']['delivery'] == 'plc_acknowledged' and value(s, 'setpoint')['value'] == 55)
        assert any(f[1] == 6 and f[2:6] == bytes.fromhex('000a0037') for f in d.requests)
        request('call', id='meter', tool='modbus_write', arguments=dict(values=[dict(key='run', value=0)]))
        state = wait('meter', lambda s: s['data']['lastWrite']['delivery'] == 'plc_acknowledged' and value(s, 'run')['value'] is False)
        passed('Writes go before reads, are acknowledged by their echo and read back')

        d.exception = (1, 6, 2)
        reply = request('call', id='meter', tool='modbus_write', arguments=dict(values=[dict(key='setpoint', value=56)]))
        wait('meter', lambda s: s['data']['lastWrite']['delivery'] == 'plc_rejected' and s['data']['lastWrite']['exceptionCode'] == 2)
        d.exception = None; passed('A Modbus exception answer is a rejected write, not a broken connection')

        d2 = dtu(port, b'DEV-0001', meter)
        state = wait('meter', lambda s: conn(s)['state'] == 'online' and d.closed.is_set())
        wait('meter', lambda s: len(d2.requests) > 2 and s['data']['ok'])
        passed('A new connection with the same packet replaces the old one')

        stranger = socket.create_connection(('127.0.0.1', port), timeout=3); stranger.sendall(b'DEV-9999')
        assert stranger.recv(16) == b'', 'no failure acknowledgement'; stranger.close()
        status = request('dialin_status')['result']
        entry = next(p for p in status if p['port'] == port)
        assert entry['registrationLength'] == 8 and entry['online'] == 1 and entry['devices'] == 1
        assert entry['rejected'][0]['reason'] == '不认识的注册包' and entry['rejected'][0]['text'] == 'DEV-9999' and entry['rejected'][0]['hex'].startswith('44 45 56')
        passed('An unknown packet is closed without an answer and listed with its bytes')

        d2.corrupt = True
        state = wait('meter', lambda s: conn(s)['state'] == 'offline' and 'CRC' in conn(s)['reason'])
        assert value(state, 'temp')['quality'] == 'stale' and value(state, 'temp')['value'] == 23.0
        d3 = dtu(port, b'DEV-0001', meter, split=True)
        wait('meter', lambda s: conn(s)['state'] == 'online' and s['data']['ok'] and value(s, 'temp')['quality'] == 'good')
        passed('A broken frame closes the connection; values turn stale; a split registration reconnects')

        # One DTU, two meters, a heartbeat, and one meter that stops answering.
        port2 = free_port(); group = {1: dict(hr={0: 100}, coils={}), 2: dict(hr={0: 200}, coils={})}
        one = dict(protocol='modbus-dialin', points=[dict(key='temp', name='T', function=3, address=0, type='int16')])
        assert start('m1', port2, reg='hex:AA 01', unit=1, heartbeat='HB', definition=one)['status'] == 0
        assert start('m2', port2, reg='hex:AA 01', unit=2, heartbeat='HB', definition=one)['status'] == 0
        g = dtu(port2, bytes.fromhex('AA01'), group, heartbeat=b'HB', after_reg=b'HB')
        wait('m1', lambda s: value(s, 'temp')['value'] == 100 and s['data']['connection']['heartbeatMs'] > 0)
        wait('m2', lambda s: value(s, 'temp')['value'] == 200)
        passed('Two units behind one DTU share its connection; heartbeats pass between frames')

        g.silent, g.late = {2}, 0.45
        wait('m2', lambda s: value(s, 'temp')['status'] == '设备应答超时' and s['data']['connection']['state'] == 'online')
        group[1]['hr'][0] = 101
        wait('m1', lambda s: value(s, 'temp')['value'] == 101, timeout=6)
        assert not g.closed.is_set()
        passed('A silent meter times out, its late answer is dropped, and its neighbour keeps reading')

        # Only a heartbeat arrives between two polls. Inspect the public snapshot.
        slow_port = free_port()
        writable = dict(one, points=[dict(one['points'][0], writable=True)])
        assert start('slow', slow_port, poll=60, timeout=3000, heartbeat='HB', definition=writable)['status'] == 0
        slow = dtu(slow_port, b'DEV-0001', group)
        initial = wait('slow', lambda s: s['data']['ok'])
        slow.sock.sendall(b'HB')
        refreshed = wait('slow', lambda s: conn(s)['heartbeatMs'] > conn(initial)['heartbeatMs'])
        assert conn(refreshed)['dataMs'] == conn(initial)['dataMs']
        assert refreshed['publishedAt'] == initial['publishedAt']
        assert len(slow.requests) == 1
        passed('Heartbeat updates the live snapshot between polls without publishing a sample')

        slow.silent = {1}  # hold the device reply until cancellation has been processed
        command = request('call', id='slow', tool='modbus_write', arguments=dict(values=[dict(key='temp', value=41)]))
        assert command['status'] == 0
        write_id = command['result']['requestId']
        wait('slow', lambda s: len(slow.requests) == 2)
        ack = slow.requests[-1]
        assert ack[1] == 6
        cancelled = request('cancel_write', id='slow', requestId=write_id, runtimeGeneration=initial['runtimeGeneration'])
        assert cancelled['status'] == 0 and cancelled['result']['delivery'] in ('queued', 'pending_response')
        slow.sock.sendall(ack)
        wait('slow', lambda s: s['data']['lastWrite']['delivery'] == 'plc_acknowledged')
        assert len(slow.requests) == 2
        request('remove', id='slow')
        passed('An in-flight dial-in write retains its device receipt after cancellation')

        request('remove', id='m1'); request('remove', id='m2')
        assert g.closed.wait(3) and refused(port2)
        passed('Removing the last device closes its connection and port')

        request('remove', id='meter')
        assert d3.closed.wait(3) and refused(port)
        blocker = socket.socket(); blocker.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); blocker.bind(('0.0.0.0', port)); blocker.listen(1)
        assert start('busy', port)['status'] == 0
        wait('busy', lambda s: s['error'] == '端口 %d 无法监听：已被占用' % port and s['data']['connection']['portError'])
        blocker.close()
        wait('busy', lambda s: s['error'] == '等待设备连入（端口 %d）' % port, timeout=10)
        request('remove', id='busy'); passed('A port in use is shown and retried')
    finally:
        for d in dtus: d.close()
        process.stdin.close(); process.wait(timeout=15)
    assert process.returncode == 0
    print(json.dumps(dict(status='passed', groups=len(results))))

if __name__ == '__main__': main()
