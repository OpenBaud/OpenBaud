"""Real manager threads, pseudo serial modem, ordinary files as GPIO endpoints."""
import fcntl
import http.client
import json
import os
from pathlib import Path
import pty
import select
import signal
import socket
import subprocess
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]

class Device:
    def __init__(self, mode='normal', config='APN=internet\nUSER=user\nPASS=secret\n', integrated=False,
                 wan_config=None, extra_env=None, reply_gate=None):
        self.tmp = tempfile.TemporaryDirectory(prefix='gw-devices-')
        self.path = Path(self.tmp.name)
        self.master, self.slave = pty.openpty()
        self.commands = []
        self.mode = mode
        self.reply_gate = reply_gate
        self.integrated = integrated
        self.stop = threading.Event()
        for pin in (40, 96, 97, 103, 104, 109, 110):
            directory = self.path/f'gpio{pin}'
            directory.mkdir()
            (directory/'direction').write_text('in')
            (directory/'value').write_text('1')
        (self.path/'config').write_text(config)
        (self.path/'button-entry.sh').write_bytes((ROOT/'deploy/btn_reboot.sh').read_bytes())
        self.log = (self.path/'out').open('w+')
        env = dict(os.environ, GW_GPIO_ROOT=str(self.path), GW_MODEM_PORT=os.ttyname(self.slave),
                   GW_RNDIS_LOCK=str(self.path/'lock'), GW_RNDIS_CONFIG=str(self.path/'config'),
                   GW_MANAGER_LOCK=str(self.path/'managers.lock'),
                   GW_BUTTON_LOCK=str(self.path/'buttons.lock'),
                   GW_BUTTON_PRIMARY_LOCK=str(self.path/'buttons-primary.lock'),
                   GW_BUTTON_ENTRY=str(self.path/'button-entry.sh'))
        args = [str(ROOT/'tests/device_fixture'), 'all' if wan_config else 'modem']
        if wan_config:
            env['GW_WAN_CONFIG'] = str(wan_config)
        if integrated:
            # A nonexistent, explicitly listed interface cannot match host routes.
            assert 'gwtest0' not in dict(socket.if_nameindex()).values()
            (self.path/'wan.conf').write_text('target 198.18.0.1\ngwtest0 unused 100\n')
            fake = ROOT/'tests/fake_codex.py'
            fake.chmod(0o755)
            with socket.socket() as sock:
                sock.bind(('127.0.0.1', 0)); self.port = sock.getsockname()[1]
            env.update(GW_TEST_MANAGERS='1', GW_MANAGER_LOCK=str(self.path/'managers.lock'),
                       GW_WAN_CONFIG=str(self.path/'wan.conf'), GW_UPLOAD_DIR=str(self.path/'uploads'),
                       FAKE_STATE=str(self.path/'boots'))
            args = [str(ROOT/'tests/event_fixture'), str(self.port), str(fake), str(self.path)]
        if extra_env:
            env.update(extra_env)
        self.thread = threading.Thread(target=self.modem, daemon=True)
        self.thread.start()
        self.proc = subprocess.Popen(args,env=env,stdout=self.log,stderr=self.log)

    def modem(self):
        pending = b''
        while not self.stop.is_set():
            if not select.select([self.master], [], [], .05)[0]:
                continue
            try:
                pending += os.read(self.master, 1024)
            except OSError:
                continue
            while b'\r' in pending:
                raw, pending = pending.split(b'\r', 1)
                cmd = raw.decode(errors='replace').strip()
                if not cmd:
                    continue
                self.commands.append(cmd)
                if self.mode == 'silent':
                    continue
                replies = {
                    'AT+QCFG="usbnet"': '+QCFG: "usbnet",3',
                    'AT+CPIN?': '+CPIN: READY',
                    'AT+COPS?': '+COPS: 0,0,"TEST OPERATOR",7',
                    'AT+QNWINFO': '+QNWINFO: "FDD LTE","46001","LTE BAND 3",1850',
                    'AT+CSQ': '+CSQ: 16,99',
                    'AT+QCCID': 'ERROR' if self.mode == 'fallback' else '+QCCID: 89860012345678901234',
                    'AT+CCID': '+CCID: 89860012345678901234',
                    'AT+CGSN': '123456789012345',
                    'AT+CGREG?': '+CGREG: 0,2' if self.mode == 'searching' else '+CGREG: 0,1',
                }
                payload = replies.get(cmd, '')
                if self.mode == 'bare_mode' and cmd == 'AT+QCFG="usbnet"':
                    payload = ''
                if self.mode == 'change_mode' and cmd == 'AT+QCFG="usbnet"':
                    payload = '+QCFG: "usbnet",1'
                if self.mode in ('activation_rejected', 'no_sim') and cmd == 'AT+CGACT=1,1':
                    payload = 'ERROR'
                if self.mode == 'no_sim':
                    if cmd in ('AT+CGACT=0,1', 'AT+QNETDEVCTL=1,1,1', 'AT+QNETDEVCTL=3,1,1',
                               'AT+CPIN?', 'AT+COPS?', 'AT+QCCID', 'AT+CCID'):
                        payload = 'ERROR'
                    elif cmd == 'AT+CGREG?':
                        payload = '+CGREG: 0,0'
                # Fragment every response so the production stream parser is exercised.
                while cmd == 'AT' and self.reply_gate and not self.reply_gate.is_set() and not self.stop.is_set():
                    self.reply_gate.wait(.02)
                answer = ('\r\n'+payload+'\r\n'+('' if payload=='ERROR' else 'OK\r\n')).encode()
                try:
                    os.write(self.master, answer[:3])
                    time.sleep(.002)
                    os.write(self.master, answer[3:])
                except OSError:
                    pass

    def state(self):
        if self.integrated:
            conn = http.client.HTTPConnection('127.0.0.1', self.port, timeout=1)
            try:
                conn.request('GET', '/api/status')
                response = conn.getresponse()
                assert response.status == 200
                status = json.loads(response.read())
                return dict(status['modem'], led=status['led'], net=status['net'], conn=status['conn'], buttons=status['buttons'])
            except OSError:
                return {}
            finally:
                conn.close()
        self.log.flush()
        # The child may be appending the final JSON line while we read it.
        # Only newline-terminated records are complete snapshots.
        lines = (self.path/'out').read_text().splitlines(keepends=True)
        states = [json.loads(line) for line in lines if line.startswith('{') and line.endswith('\n')]
        return states[-1] if states else {}

    def wait(self, predicate, timeout=5):
        until = time.monotonic()+timeout
        while time.monotonic() < until:
            state = self.state()
            if predicate(state):
                return state
            assert self.proc.poll() is None, (self.path/'out').read_text()
            time.sleep(.02)
        raise AssertionError((self.state(), self.commands))

    def close(self):
        started = time.monotonic()
        self.proc.terminate()
        # GPIO shutdown must stay prompt even when LeakSanitizer's exit scan
        # takes longer on embedded ARM. Its process-reaping budget is separate.
        while (self.path/'gpio97/value').read_text() != '1':
            assert time.monotonic()-started < 1, 'device shutdown did not release LEDs'
            time.sleep(.01)
        try:
            self.proc.wait(timeout=float(os.environ.get('GW_TEST_EXIT_TIMEOUT','2')))
        except subprocess.TimeoutExpired:
            self.proc.kill(); self.proc.wait()
            raise
        assert self.proc.returncode == 0, (self.path/'out').read_text()
        if 'GW_TEST_EXIT_TIMEOUT' not in os.environ:
            assert time.monotonic()-started < 1
        self.stop.set()
        self.thread.join(timeout=1)
        os.close(self.master); os.close(self.slave)
        for pin in (97, 104, 109, 110):
            assert (self.path/f'gpio{pin}'/'value').read_text() == '1'
        assert (self.path/'gpio40/value').read_text() == '1'
        self.log.close()
        self.tmp.cleanup()

def main():
    for mode in ('normal', 'fallback', 'bare_mode', 'searching'):
        device = Device(mode)
        try:
            expected = 'SEARCHING' if mode == 'searching' else 'REGISTERED'
            state = device.wait(lambda s: s.get('registration') == expected)
            assert state['csq'] == -81 and state['imei'] == '123456789012345', state
            assert state['iccid'] == '89860012345678901234'
            assert state['badPolls'] == 0 and state['hwManaged']
            assert device.wait(lambda s: s.get('led',{}).get('hwManaged'))['led']['mode'] == 'gpio'
            assert (device.path/'gpio97/value').read_text() == '0'
            if mode != 'searching':
                until = time.monotonic()+1
                while (device.path/'gpio104/value').read_text() != '0' and time.monotonic()<until:
                    time.sleep(.02)
                assert (device.path/'gpio104/value').read_text() == '0'
            assert 'AT+QCFG="usbnet",3' not in device.commands
            assert 'AT+CFUN=1,1' not in device.commands
            # A second process cannot open a competing serial owner.
            lock = (device.path/'lock').open('r+')
            try:
                try:
                    fcntl.flock(lock, fcntl.LOCK_EX|fcntl.LOCK_NB)
                    raise AssertionError('RNDIS singleton lock was not held')
                except BlockingIOError:
                    pass
            finally:
                lock.close()
            assert 'secret' not in (device.path/'out').read_text()
        finally:
            device.close()
    print('PASS RNDIS dial/status, fragmented AT, ICCID fallback, bare-OK mode guard, searching and active-low LED')

    for mode in ('activation_rejected', 'no_sim'):
        device = Device(mode)
        try:
            state = device.wait(lambda s: s.get('phase') == 'monitoring')
            assert state['available'] and state['powerCycles'] == 0
            assert 'AT+QNETDEVCTL=3,1,1' in device.commands and 'AT+CPIN?' in device.commands
            assert state['csq'] == -81 and state['imei'] == '123456789012345'
            if mode == 'no_sim':
                assert state['sim'] == 'ERROR' and state['registration'] == 'UNREGISTERED'
                assert state['badPolls'] == 1 and state['error'] == 'PDP activation rejected'
                device.wait(lambda s: s.get('badPolls') == 2, timeout=6)
                assert device.commands.count('AT') == 1 and device.commands.count('AT+CGACT=1,1') == 1
                device.mode = 'normal'
                state = device.wait(lambda s: s.get('registration') == 'REGISTERED' and not s.get('error'), timeout=8)
                assert device.commands.count('AT+CGACT=0,1') == 1
                for command in ('AT+CGACT=1,1', 'AT+QNETDEVCTL=1,1,1', 'AT+QNETDEVCTL=3,1,1'):
                    assert device.commands.count(command) == 2, device.commands
            assert state['registration'] == 'REGISTERED' and state['badPolls'] == 0 and not state['error']
        finally:
            device.close()
    print('PASS registration recovery retries a rejected dial without deactivating the modem')

    device = Device(config='')
    try:
        device.wait(lambda s:s.get('registration')=='REGISTERED')
        automatic='AT+QICSGP=1,1,"","","",0'
        trial='AT+QICSGP=1,1,"trial.apn","","",0'
        for settings,command in [('APN=trial.apn\nAUTH=0\n',trial),('',automatic)]:
            mark=len(device.commands)
            (device.path/'config').write_text(settings)
            device.proc.send_signal(signal.SIGHUP)
            device.wait(lambda s:'AT+CGREG?' in device.commands[mark:] and s.get('registration')=='REGISTERED')
            cycle=device.commands[mark:]
            assert cycle.index('AT+CGACT=0,1') < cycle.index(command) < cycle.index('AT+CGACT=1,1'),cycle
    finally:
        device.close()
    print('PASS restoring an automatic APN programs an empty PDP context before redial')

    device = Device('change_mode')
    try:
        device.wait(lambda s: s.get('phase') == 'usb_reboot')
        assert 'AT+QCFG="usbnet",3' in device.commands and 'AT+CFUN=1,1' in device.commands
    finally:
        device.close()
    print('PASS modem soft-reboot wait is interruptible; shutdown turns LEDs off and preserves modem power')

    device = Device(config='APN=bad"command\n')
    try:
        device.wait(lambda s: s.get('error') == 'invalid APN configuration')
        assert not device.commands
        (device.path/'config').write_text('APN=internet\n')
        device.proc.send_signal(signal.SIGHUP)
        device.wait(lambda s: s.get('registration') == 'REGISTERED')
    finally:
        device.close()
    print('PASS invalid APN rejected without AT injection, SIGHUP reload recovers')

    device = Device('silent')
    try:
        device.wait(lambda s: s.get('badPolls',0) >= 1)
        assert device.state()['registration'] == 'DISCONNECTED'
    finally:
        device.close()
    print('PASS serial timeout transitions to retry without blocking shutdown')

    with tempfile.TemporaryDirectory(prefix='gw-wan-start-') as temporary:
        assert 'gwtest0' not in dict(socket.if_nameindex()).values()
        config = Path(temporary)/'wan.conf'
        config.write_text('target invalid-address\n')
        device = Device(wan_config=config)
        try:
            state = device.wait(lambda s: s.get('registration') == 'REGISTERED' and
                                s.get('buttons',{}).get('armed') and s.get('led',{}).get('hwManaged'))
            assert state['wan']['error'] and not state['wan']['managed'] and not state['wan']['internetOnline']
            config.write_text('target 198.18.0.1\ngwtest0 unused 100\n')
            device.proc.send_signal(signal.SIGHUP)
            state = device.wait(lambda s: s.get('wan',{}).get('managed') and not s['wan']['error'] and
                                s.get('registration') == 'REGISTERED')
            assert state['buttons']['armed'] and state['buttons']['requests'] == 0 and state['led']['hwManaged']
        finally:
            device.close()
    print('PASS invalid WAN at startup leaves the button, LED and modem available; reload starts WAN')

    device = Device(integrated=True)
    try:
        state = device.wait(lambda s: s.get('registration') == 'REGISTERED' and s.get('conn',{}).get('state') == 'ready')
        assert state['net']['wan']['managed'] and not state['net']['wan']['hasDefaultRoute'], state
        assert state['led']['hwManaged']
        assert state['buttons']['managed'] and state['buttons']['armed'] and state['buttons']['requests'] == 0
        assert len(list(Path(f'/proc/{device.proc.pid}/task').iterdir())) == 5
        # Some embedded kernels omit task/*/children (CHECKPOINT_RESTORE).
        # /proc/<pid>/stat reports the parent's process ID for every child.
        children = []
        for entry in Path('/proc').glob('[0-9]*/stat'):
            try:
                fields = entry.read_text().rsplit(')', 1)[1].split()
                if int(fields[1]) == device.proc.pid:
                    children.append(entry.parent.name)
            except (FileNotFoundError, ProcessLookupError, PermissionError):
                continue
        assert len(children) == 1, children
        (device.path/'config').write_text('APN=reloaded\n')
        device.proc.send_signal(signal.SIGHUP)
        device.wait(lambda s: any('reloaded' in command for command in device.commands))
    finally:
        device.close()
    assert not Path(f'/proc/{children[0]}').exists()
    print('PASS integrated HTTP + disk + Codex + telemetry + shared devices: five threads, only the Codex child, reload and clean shutdown')

if __name__ == '__main__':
    main()
