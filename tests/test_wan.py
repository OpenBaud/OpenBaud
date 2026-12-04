"""Run ONLY inside: unshare -n env GW_NETWORK_TEST_ISOLATED=1 python3 tests/test_wan.py."""
import json
import os
from pathlib import Path
import signal
import socket
import select
import subprocess
import tempfile
import threading
import time
from test_devices import Device

ROOT=Path(__file__).resolve().parents[1]
assert os.environ.get('GW_NETWORK_TEST_ISOLATED')=='1', 'A private network namespace is required'
assert {name for _,name in socket.if_nameindex()} == {'lo'}, 'Refusing to change a namespace containing real interfaces'
def ip(*args):
    return subprocess.check_output(['ip',*map(str,args)],text=True)

def check_observed(iface, online):
    before = ip('route','show','table','all')
    output = subprocess.check_output([str(ROOT/'tests/device_fixture'), 'observe'], timeout=6)
    state = json.loads(output)
    assert state == dict(managed=False, checked=True, internetOnline=online,
                         hasDefaultRoute=bool(iface), activeInterface=iface, error=False), state
    assert ip('route','show','table','all') == before

def assert_shared_progress(device, gate):
    tasks=list(Path(f'/proc/{device.proc.pid}/task').iterdir())
    assert len(tasks)==2, 'Fixture main + exactly one shared device thread required'
    def cpu():
        fields=Path(f'/proc/{device.proc.pid}/stat').read_text().rsplit(')',1)[1].split()
        return (int(fields[11])+int(fields[12]))/os.sysconf('SC_CLK_TCK')
    cpu_before=cpu()
    started=time.monotonic()
    gate.set()  # AT replies begin only AFTER a WAN operation is pending.
    state=device.wait(lambda s:s.get('registration')=='SEARCHING',timeout=.7)
    serial_elapsed=time.monotonic()-started
    pin=device.path/'gpio104/value'
    previous=pin.read_text();changes=0
    while time.monotonic()-started<1.3:
        current=pin.read_text()
        if current!=previous:
            changes+=1;previous=current
        time.sleep(.01)
    assert changes>=2, f'WAN wait delayed LED blinking ({changes} edges)'
    assert time.monotonic()-started<1.8, 'Checks did not complete during the 2s WAN wait'
    assert cpu()-cpu_before<.25, 'Shared device loop busy-spins while awaiting WAN'
    return serial_elapsed
names=[f'gw-wan-{os.getpid()}-{i}' for i in range(2)]
proc=None
with tempfile.TemporaryDirectory(prefix='gw-wan-test-') as directory:
    temp=Path(directory)
    config=temp/'wan.conf'
    config.write_text('target 198.18.0.1\nwa0 p0 100\nwa1 p1 200\n')
    try:
        ip('link','set','lo','up')
        check_observed('', False)
        for i,name in enumerate(names):
            ip('netns','add',name)
            ip('link','add',f'wa{i}','type','veth','peer','name',f'pa{i}')
            ip('link','set',f'pa{i}','netns',name)
            ip('addr','add',f'10.77.{i}.2/24','dev',f'wa{i}')
            ip('link','set',f'wa{i}','up')
            ip('-n',name,'link','set','lo','up')
            ip('-n',name,'addr','add','198.18.0.1/32','dev','lo')
            ip('-n',name,'addr','add',f'10.77.{i}.1/24','dev',f'pa{i}')
            ip('-n',name,'link','set',f'pa{i}','up')
            ip('route','add','default','via',f'10.77.{i}.1','dev',f'wa{i}','metric',(i+1)*100)
        ip('-n',names[0],'addr','add','223.5.5.5/32','dev','lo')
        ip('-n',names[1],'addr','add','1.1.1.1/32','dev','lo')
        ip('route','add','1.1.1.1/32','via','10.77.1.1','dev','wa1')
        check_observed('wa0', False)
        with subprocess.Popen(['ip','netns','exec',names[1],'python3','-uc',
                "import socket;s=socket.socket();s.bind(('1.1.1.1',443));s.listen();print('ready');s.accept()"],
                stdout=subprocess.PIPE, text=True) as server:
            try:
                assert server.stdout.readline().strip() == 'ready'
                check_observed('wa1', True)
            finally:
                server.terminate()
        ip('route','del','1.1.1.1/32')
        print('PASS generic WAN reports no route, unreachable uplink and verified fallback without changing routes',flush=True)
        ip('route','add','203.0.113.0/24','via','10.77.0.1','dev','wa0')
        ip('route','add','table','123','default','via','10.77.0.1','dev','wa0')
        policy_tables = 'default' in ip('route','show','table','123')
        if not policy_tables:
            # CONFIG_IP_MULTIPLE_TABLES=n silently puts this route in main.
            # Detect the fixture capability before starting the code under test.
            ip('route','del','default','via','10.77.0.1','dev','wa0','metric','0')
            print('SKIP policy-table preservation: kernel has no independent table 123',flush=True)
        backup='10.77.0.254'
        ip('-n',names[0],'addr','add',backup+'/24','dev','pa0')
        ip('route','add','default','via',backup,'dev','wa0','proto','static','metric','600')
        log=(temp/'out').open('w+')
        proc=subprocess.Popen([str(ROOT/'tests/device_fixture'),'wan'],stdout=log,stderr=log,
                              env=dict(os.environ,GW_WAN_CONFIG=str(config),GW_MANAGER_LOCK=str(temp/'manager.lock')))
        def wait(iface,timeout=18):
            end=time.monotonic()+timeout
            while time.monotonic()<end:
                lines=(temp/'out').read_text().splitlines()
                states=[json.loads(line) for line in lines if line.startswith('{')]
                if states and states[-1]['activeInterface']==iface and not states[-1]['error']:
                    return states[-1]
                assert proc.poll() is None
                time.sleep(.05)
            raise AssertionError((lines[-5:],ip('route','show')))
        def defaults():
            return json.loads(ip('-j','route','show','default'))
        def verify(iface):
            rows=defaults()
            standby=[r for r in rows if r['gateway']==backup]
            if keep_backup:
                assert len(standby)==1 and standby[0]['protocol']=='static' and standby[0]['metric']==600,rows
            else:
                assert not standby and len(rows)==2,rows
            assert min(rows,key=lambda r:r.get('metric',0))['dev']==iface,rows
            assert '203.0.113.0/24' in ip('route','show')
            if policy_tables:
                assert 'default' in ip('route','show','table','123')
        keep_backup=True
        wait('wa0');verify('wa0')
        print('PASS native ICMP/netlink selects primary; unrelated routes preserved',flush=True)
        ip('netns','exec',names[0],'sysctl','-qw','net.ipv4.icmp_echo_ignore_all=1')
        wait('wa1');verify('wa1')
        print('PASS WAN failure demotes primary and promotes secondary',flush=True)
        ip('netns','exec',names[0],'sysctl','-qw','net.ipv4.icmp_echo_ignore_all=0')
        wait('wa0');verify('wa0')
        print('PASS automatic failback restores primary without accumulating defaults',flush=True)
        print('PASS independent static standby gateway survives reconciles, failover and failback',flush=True)
        keep_backup=False
        ip('route','del','default','via',backup,'dev','wa0','metric','600')
        end=time.monotonic()+5
        while len(defaults())!=2:
            assert time.monotonic()<end,defaults()
            time.sleep(.05)
        ip('route','add','default','via','10.77.0.1','dev','wa0','metric','100')
        end=time.monotonic()+5
        while len(defaults())!=2:
            assert time.monotonic()<end,defaults()
            time.sleep(.05)
        # Add the backup after policy has already taken ownership of the primary.
        keep_backup=True
        ip('route','add','default','via',backup,'dev','wa0','proto','static','metric','600')
        config.write_text('target 198.18.0.1\nwa1 p1 100\nwa0 p0 200\n')
        proc.send_signal(signal.SIGHUP)
        wait('wa1');verify('wa1')
        keep_backup=False
        ip('route','del','default','via',backup,'dev','wa0','metric','600')
        print('PASS DHCP renewal, priority reload and a later-added static standby retain their next hops',flush=True)
        config.write_text('target 198.18.0.1\nwg0 forbidden 100\n')
        proc.send_signal(signal.SIGHUP)
        time.sleep(.3)
        verify('wa1')
        print('PASS tunnel interface rejected; invalid reload retains current routing policy',flush=True)
        # wa1 owns metric 90. Select wa0 at that same metric and retire the previous policy route.
        config.write_text('target 198.18.0.1\nwa0 p0 100\n')
        proc.send_signal(signal.SIGHUP)
        wait('wa0')
        assert len(defaults())==1 and defaults()[0]['dev']=='wa0' and defaults()[0]['metric']==90,defaults()
        print('PASS reload replaces and retires the previous policy-owned route',flush=True)
        config.write_text('target 198.18.0.1\nwa0 p0 120\n')
        proc.send_signal(signal.SIGHUP)
        end=time.monotonic()+4
        while not any(r.get('dev')=='wa0' and r.get('metric')==110 for r in defaults()):
            assert time.monotonic()<end,defaults()
            time.sleep(.05)
        ip('route','add','default','via','10.77.1.1','dev','wa1','proto','static','metric',90)
        before=defaults()
        # A static default on the excluded interface keeps ownership of its metric.
        config.write_text('target 198.18.0.1\nwa0 p0 100\n')
        proc.send_signal(signal.SIGHUP)
        end=time.monotonic()+4
        while True:
            states=[json.loads(line) for line in (temp/'out').read_text().splitlines() if line.startswith('{')]
            if states and states[-1]['error'] and states[-1]['activeInterface']=='':break
            assert time.monotonic()<end,states[-1:]
            time.sleep(.05)
        assert not states[-1]['internetOnline'] and defaults()==before,(states[-1],before,defaults())
        print('PASS metric collision fails without replacing an unmanaged interface default',flush=True)

        proc.terminate();proc.wait(timeout=3);assert proc.returncode==0
        proc=None;log.close()
        config.write_text('target 198.18.0.1\nwa0 p0 50\n')
        ip('netns','exec',names[0],'sysctl','-qw','net.ipv4.icmp_echo_ignore_all=1')
        before=defaults()
        # ETH_P_ALL includes outgoing frames; filter IPv4 below.
        monitor=socket.socket(socket.AF_PACKET,socket.SOCK_DGRAM,socket.htons(0x0003))
        monitor.bind(('wa0',0))
        gate=threading.Event()
        device=Device('searching',wan_config=config,reply_gate=gate)
        try:
            end=time.monotonic()+2
            while True:
                assert time.monotonic()<end, ('WAN probe not observed',device.state())
                if not select.select([monitor],[],[],.1)[0]:continue
                packet=monitor.recv(4096)
                if len(packet)<20 or packet[0]>>4!=4:continue
                offset=(packet[0]&15)*4
                if len(packet)>=offset+8 and packet[9]==1 and packet[offset]==8:
                    if int.from_bytes(packet[offset+4:offset+6],'big')==(device.proc.pid&65535):break
            elapsed=assert_shared_progress(device,gate)
            device.wait(lambda s:s.get('wan',{}).get('hasDefaultRoute'),timeout=2)
            assert not device.state()['wan']['internetOnline']
            assert defaults()==before
        finally:
            device.close();monitor.close()
        print(f'PASS pending ICMP timeout: AT progressed in {elapsed:.3f}s, LEDs kept blinking, no busy spin',flush=True)

        ip('netns','exec',names[0],'sysctl','-qw','net.ipv4.icmp_echo_ignore_all=0')
        marker=temp/'ack-pending'
        preload=':'.join(filter(None,(os.environ.get('GW_TEST_PRELOAD_PREFIX'),str(ROOT/'tests/drop_route_ack.so'))))
        gate=threading.Event()
        device=Device('searching',wan_config=config,reply_gate=gate,
                      extra_env={'LD_PRELOAD':preload,'GW_TEST_DROP_ROUTE_ACK':str(marker)})
        try:
            end=time.monotonic()+2
            while not marker.exists():
                assert time.monotonic()<end, device.state()
                time.sleep(.01)
            elapsed=assert_shared_progress(device,gate)
            device.wait(lambda s:s.get('wan',{}).get('error'),timeout=2)
            assert defaults()==before, 'Pending delete ran without an add ACK'
            device.proc.send_signal(signal.SIGHUP)
            device.wait(lambda s:s.get('wan',{}).get('activeInterface')=='wa0' and not s['wan']['error'],timeout=4)
            assert len(defaults())==2
        finally:
            device.close()
        print(f'PASS missing route ACK: AT progressed in {elapsed:.3f}s, LEDs kept blinking, timeout preserved routes and reload recovered',flush=True)
    finally:
        if proc:
            started=time.monotonic();proc.terminate();proc.wait(timeout=3)
            assert proc.returncode==0 and time.monotonic()-started<1
            log.close()
        for name in names:
            subprocess.run(['ip','netns','del',name],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
