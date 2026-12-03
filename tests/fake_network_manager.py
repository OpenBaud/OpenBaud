#!/usr/bin/env python3
"""NetworkManager protocol double on a PRIVATE session bus, never the system bus."""
import json
import os
from pathlib import Path
import dbus
import dbus.service
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib

DBusGMainLoop(set_as_default=True)
address = os.environ['GW_TEST_DBUS_ADDRESS']
assert address != 'unix:path=/run/dbus/system_bus_socket'
bus = dbus.bus.BusConnection(address)
name = dbus.service.BusName('org.freedesktop.NetworkManager', bus)
NM = 'org.freedesktop.NetworkManager'
ROOT = '/org/freedesktop/NetworkManager'
log = Path(os.environ['GW_TEST_NM_LOG'])
fault_file = os.environ.get('GW_TEST_NM_FAULTS')
def faults():
    return json.loads(Path(fault_file).read_text()) if fault_file and Path(fault_file).exists() else {}
state = {'events': [], 'active': False, 'saved': False, 'checkpoint': False, 'hotspot':False, 'ntp':True,
         'generation':0, 'appliedVersion':12, 'purposes':{'eth-test':[True,False],'wlan0':[False,False]},
         'dnsRestrictions':{'eth-test':[False,False],'wlan0':[False,False]}, 'dnsCounts':{'eth-test':1,'wlan0':0}}
time_name = dbus.service.BusName('org.freedesktop.timedate1', bus)
system_name = dbus.service.BusName('org.freedesktop.systemd1', bus)

def record(event, **extra):
    state['events'].append(event)
    state.update(extra)
    log.write_text(json.dumps(state))

def verify_ip_properties(connection):
    if not faults().get('advancedIp'):
        return
    assert connection['802-3-ethernet']['mtu'] == 1400
    ipv4, ipv6 = connection['ipv4'], connection['ipv6']
    assert list(ipv4['dns-search']) == ['site.invalid']
    assert ipv4['route-data'][0]['table'] == 103 and 'routes' not in ipv4
    assert ipv6['method'] == 'manual' and ipv6['address-data'][0]['address'] == '2001:db8::7'

class Manager(dbus.service.Object):
    @dbus.service.method('org.freedesktop.DBus.Properties', in_signature='ss', out_signature='v')
    def Get(self, interface, prop):
        assert interface==NM and prop=='Checkpoints'
        return dbus.Array([dbus.ObjectPath(ROOT+'/Checkpoint/1')] if state['checkpoint'] else [],signature='o')

    @dbus.service.method(NM, in_signature='s', out_signature='o')
    def GetDeviceByIpIface(self, iface):
        return ROOT+'/Devices/'+{'eth-test':'1','p2p0':'2','wlan0':'4'}[str(iface)]

    @dbus.service.method(NM, in_signature='ooo', out_signature='o')
    def ActivateConnection(self, connection, device, specific):
        assert connection==ROOT+'/Settings/2' and device==ROOT+'/Devices/2' and specific=='/'
        record('rescue-activate',hotspot=True)
        return ROOT+'/ActiveConnection/2'
    @dbus.service.method(NM, in_signature='', out_signature='ao')
    def GetDevices(self):
        devices = [ROOT+'/Devices/1', ROOT+'/Devices/2', ROOT+'/Devices/3', ROOT+'/Devices/4']
        if faults().get('offline'): devices.append(ROOT+'/Devices/5')
        return devices

    @dbus.service.method(NM, in_signature='aouu', out_signature='o')
    def CheckpointCreate(self, devices, timeout, flags):
        assert len(devices)==1 and str(devices[0]) in (ROOT+'/Devices/1',ROOT+'/Devices/4') and timeout == 90 and flags == 0
        generation=state['generation']+1
        record('checkpoint', checkpoint=True, checkpointDevice=str(devices[0]), generation=generation, destroyAttempts=0)
        # Accelerated daemon watchdog for tests; the production caller must send 90.
        def expire():
            if state['checkpoint'] and state['generation']==generation:
                record('auto-rollback', checkpoint=False, active=False)
            return False
        GLib.timeout_add(faults().get('watchdogMs',1800), expire)
        return ROOT+'/Checkpoint/1'

    @dbus.service.method(NM, in_signature='a{sa{sv}}ooa{sv}', out_signature='ooa{sv}')
    def AddAndActivateConnection2(self, connection, device, specific, options):
        assert state['checkpoint'] and device == state['checkpointDevice'] and specific == '/'
        assert options['persist'] == 'volatile'
        assert not connection['connection']['autoconnect']
        if faults().get('station') and str(device).endswith('/4'):
            state['wifiDisconnected']=False
        assert connection['connection']['uuid']
        verify_ip_properties(connection)
        assert connection['ipv4']['method'] in ('auto', 'manual')
        if connection['ipv4']['method'] == 'manual':
            assert connection['ipv4']['address-data'][0]['address'] == '192.0.2.8'
        local4=bool(connection['ipv4']['never-default']);local6=bool(connection['ipv6']['never-default'])
        ignore4=bool(connection['ipv4'].get('ignore-auto-dns',False));ignore6=bool(connection['ipv6'].get('ignore-auto-dns',False))
        if local4 and local6 and ignore4 and ignore6:
            assert connection['ipv4']['ignore-auto-dns'] and 'gateway' not in connection['ipv4'] and 'dns' not in connection['ipv4']
        record('activate', active=True, saved=False, local4=local4, local6=local6,
               ignore4=ignore4,ignore6=ignore6,
               gateway=str(connection['ipv4'].get('gateway','')),dnsCount=len(connection['ipv4'].get('dns',[])),
               candidate=str(connection['connection']['uuid']))
        return ROOT+'/Settings/1', ROOT+'/ActiveConnection/1', {}

    @dbus.service.method(NM, in_signature='o', out_signature='')
    def CheckpointDestroy(self, checkpoint):
        assert checkpoint==ROOT+'/Checkpoint/1'
        if not state['checkpoint']:
            raise dbus.DBusException('fixture checkpoint expired',name=NM+'.InvalidArguments')
        if state['destroyAttempts'] < faults().get('rejectDestroy',0):
            record('destroy-rejected',destroyAttempts=state['destroyAttempts']+1)
            raise dbus.DBusException('temporary checkpoint error',name=NM+'.Failed')
        record('confirm', checkpoint=False)

    @dbus.service.method(NM, in_signature='o', out_signature='a{su}')
    def CheckpointRollback(self, checkpoint):
        if faults().get('rollbackFailure'):
            record('rollback-failed',checkpoint=False)
            return {state['checkpointDevice']:dbus.UInt32(3)}
        record('rollback', checkpoint=False, active=False)
        return {state['checkpointDevice']: 0}

class Device(dbus.service.Object):
    def __init__(self, index, iface, kind):
        super().__init__(bus, ROOT+'/Devices/'+str(index))
        self.iface, self.kind = iface, kind

    def station_connected(self):
        return self.iface=='wlan0' and faults().get('station') and not state.get('wifiDisconnected')

    @dbus.service.method(NM+'.Device', in_signature='', out_signature='')
    def Disconnect(self):
        assert self.station_connected() and not state['checkpoint']
        record('wifi-disconnect',wifiDisconnected=True)

    @dbus.service.method('org.freedesktop.DBus.Properties', in_signature='s', out_signature='a{sv}')
    def GetAll(self, interface):
        assert interface == NM+'.Device'
        state = 20 if self.iface == 'eth1' else 30 if self.iface == 'wlan0' else 100
        active='/'
        if self.station_connected():
            state=100
            active=ROOT+'/ActiveConnection/'+str(faults().get('stationId',7))
        return {'Interface': self.iface, 'DeviceType': dbus.UInt32(self.kind), 'State': dbus.UInt32(state),
                'ActiveConnection':dbus.ObjectPath(active)}

    @dbus.service.method(NM+'.Device', in_signature='u', out_signature='a{sa{sv}}t')
    def GetAppliedConnection(self, flags):
        assert flags==0
        local4,local6=state['purposes'].get(self.iface,[False,False])
        ignore4,ignore6=state['dnsRestrictions'].get(self.iface,[False,False])
        count=state['dnsCounts'].get(self.iface,0)
        addresses=['192.0.2.7'] + (['192.0.2.70'] if self.iface=='eth-test' and faults().get('multiAddress') else [])
        version=state['appliedVersion']+faults().get('appliedVersionDelta',0)
        applied = {'connection':{'id':'effective-fixture'},'ipv4':{'method':'manual','gateway':'192.0.2.1','never-default':dbus.Boolean(local4),
                'ignore-auto-dns':dbus.Boolean(ignore4),
                'address-data':dbus.Array([dbus.Dictionary({'address':ip,'prefix':dbus.UInt32(24)},signature='sv') for ip in addresses],signature='a{sv}'),
                'dns':dbus.Array([dbus.UInt32(0x010200c0)] if count else [],signature='u')},
                'ipv6':{'method':'auto','never-default':dbus.Boolean(local6),'ignore-auto-dns':dbus.Boolean(ignore6),
                        'dns':dbus.Array([],signature='ay' if self.iface=='eth-test' else 's')}}
        if self.iface == 'eth-test' and faults().get('advancedIp'):
            applied['802-3-ethernet']={'mtu':dbus.UInt32(1400)}
            applied['ipv4'].update({
                'dns-data': dbus.Array(['192.0.2.1'], signature='s'),
                'dns-search': dbus.Array(['site.invalid'], signature='s'),
                'route-data': dbus.Array([dbus.Dictionary({'dest':'198.51.100.0','prefix':dbus.UInt32(24),
                    'next-hop':'192.0.2.254','table':dbus.UInt32(103)}, signature='sv')], signature='a{sv}'),
                'routes': dbus.Array([], signature='au'),
            })
            applied['ipv6'].update({'method':'manual','address-data':dbus.Array([
                dbus.Dictionary({'address':'2001:db8::7','prefix':dbus.UInt32(64)},signature='sv')],signature='a{sv}')})
        if self.iface=='eth-test' and faults().get('enterprise'):
            applied['802-1x']={'eap':dbus.Array(['tls'],signature='s'),'identity':'fixture'}
        return applied, dbus.UInt64(version)

    @dbus.service.method(NM+'.Device.Wireless', in_signature='', out_signature='ao')
    def GetAllAccessPoints(self):
        assert self.iface=='wlan0'
        return [ROOT+'/AccessPoint/'+str(i) for i in range(1,34)]

    @dbus.service.method(NM+'.Device.Wireless', in_signature='a{sv}', out_signature='')
    def RequestScan(self, options):
        assert self.iface=='wlan0' and not options
        record('scan')

    @dbus.service.method('org.freedesktop.DBus.Properties', in_signature='ss', out_signature='v')
    def Get(self, interface, prop):
        if self.iface=='eth1' and prop=='Carrier': return dbus.Boolean(faults().get('carrier',False))
        if prop=='Mode': return dbus.UInt32(faults().get('stationMode',2) if self.iface=='wlan0' else 3)
        if prop=='State' and self.iface=='wlan0': return dbus.UInt32(100 if self.station_connected() else 30)
        if prop=='ActiveConnection':
            if self.iface=='p2p0': return dbus.ObjectPath(ROOT+'/ActiveConnection/2' if state['hotspot'] else '/')
            active=state['active'] and self.__dbus_object_path__==state.get('checkpointDevice')
            return dbus.ObjectPath(ROOT+'/ActiveConnection/1' if active else '/')
        raise ValueError(prop)

class AccessPoint(dbus.service.Object):
    def __init__(self, bus, path):
        super().__init__(bus, path)
        self.secure=not path.endswith('/33')
        self.strength=81 if path.endswith('/32') else 60 if self.secure else 95
    @dbus.service.method('org.freedesktop.DBus.Properties', in_signature='s', out_signature='a{sv}')
    def GetAll(self, interface):
        assert interface==NM+'.AccessPoint'
        secure=self.secure
        return {'Ssid':dbus.ByteArray(b'Fixture Wi-Fi' if secure else b'Open fixture'),
                'Strength':dbus.Byte(self.strength),'Flags':dbus.UInt32(1 if secure else 0),
                'WpaFlags':dbus.UInt32(0),'RsnFlags':dbus.UInt32(0x100 if secure else 0)}

class Active(dbus.service.Object):
    @dbus.service.method('org.freedesktop.DBus.Properties', in_signature='ss', out_signature='v')
    def Get(self, interface, prop):
        if prop=='Connection': return dbus.ObjectPath(ROOT+'/Settings/2')
        if prop=='Uuid': return dbus.String(faults().get('effectiveUuid',state['candidate']))
        assert interface == NM+'.Connection.Active' and prop == 'State'
        if self.__dbus_object_path__.endswith('/2'):
            return dbus.UInt32(faults().get('hotspotState',2) if state['hotspot'] else 4)
        return dbus.UInt32(2 if state['active'] else 4)

class Connection(dbus.service.Object):
    @dbus.service.method(NM+'.Settings.Connection', in_signature='', out_signature='a{sa{sv}}')
    def GetSettings(self):
        num = self.__dbus_object_path__.rsplit('/',1)[1]
        if faults().get('offline') and num in ('40','41') and not faults().get('noProfile'):
            primary = num == '41'
            address = faults().get('externalAddress',state.get('offlineAddress','192.168.88.222'))
            return {'connection':{'type':'802-3-ethernet','id':'primary' if primary else 'fallback',
                    'interface-name':'eth1','uuid':'00000000-0000-4000-8000-0000000000'+num,
                    'autoconnect-priority':dbus.Int32(100 if primary else 0),'zone':'test-zone'},
                    '802-3-ethernet':{'mtu':dbus.UInt32(1430)},
                    'ipv6':{'method':'ignore'},
                    'ipv4':{'method':'manual','gateway':'192.168.88.1',
                    'address-data':dbus.Array([dbus.Dictionary({'address':address,'prefix':dbus.UInt32(24)},signature='sv')],signature='a{sv}')}}
        if int(self.__dbus_object_path__.rsplit('/',1)[1]) >= 10:
            return {'connection':{'type':'802-3-ethernet','id':'ordinary'}}
        return {'connection': {'uuid':'00000000-0000-4000-8000-000000000002','id':'fixture-rescue','interface-name':'p2p0'},
                '802-11-wireless':{'mode':'ap','ssid':dbus.ByteArray(b'Fixture Rescue')},
                '802-11-wireless-security':{'key-mgmt':'wpa-psk'},
                'ipv4':{'method':'shared','address-data':dbus.Array([dbus.Dictionary({'address':'192.0.2.1','prefix':dbus.UInt32(24)},signature='sv')],signature='a{sv}')}}
    @dbus.service.method(NM+'.Settings.Connection', in_signature='a{sa{sv}}', out_signature='')
    def Update(self, settings):
        assert self.__dbus_object_path__.endswith('/41')
        assert settings['connection']['uuid'].endswith('41') and settings['connection']['zone']=='test-zone'
        assert settings['802-3-ethernet']['mtu']==1430 and settings['ipv6']['method']=='ignore'
        record('offline-update',offlineAddress=str(settings['ipv4']['address-data'][0]['address']))

    @dbus.service.method('org.freedesktop.DBus.Properties', in_signature='ss', out_signature='v')
    def Get(self, interface, prop):
        assert interface==NM+'.Settings.Connection' and prop=='Unsaved'
        return dbus.Boolean(not state['saved'])

    @dbus.service.method(NM+'.Settings.Connection', in_signature='a{sa{sv}}ua{sv}', out_signature='a{sv}',
                         async_callbacks=('ack','error'))
    def Update2(self, connection, flags, options, ack, error):
        assert state['checkpoint'] and flags == 1
        if faults().get('saveFailure'):
            record('save-failed',saved=False)
            error(dbus.DBusException('fixture disk error',name=NM+'.Settings.Failed'))
            return
        if faults().get('holdBeforeSave'):
            record('save-held',saved=False)
            return
        assert connection['connection']['autoconnect'] and connection['connection']['uuid']
        verify_ip_properties(connection)
        assert bool(connection['ipv4']['never-default'])==state['local4']
        assert bool(connection['ipv6']['never-default'])==state['local6']
        state['purposes'][str(connection['connection']['interface-name'])]=[state['local4'],state['local6']]
        state['dnsRestrictions'][str(connection['connection']['interface-name'])]=[state['ignore4'],state['ignore6']]
        state['dnsCounts'][str(connection['connection']['interface-name'])]=state['dnsCount']
        record('save', saved=True, appliedVersion=state['appliedVersion']+1)
        if not faults().get('holdAfterSave'):
            ack({})

class Settings(dbus.service.Object):
    @dbus.service.method(NM+'.Settings', in_signature='a{sa{sv}}', out_signature='o')
    def AddConnection(self, settings):
        assert faults().get('noProfile') and settings['connection']['autoconnect']
        assert settings['connection']['interface-name']=='eth1'
        record('offline-add')
        return ROOT+'/Settings/41'
    @dbus.service.method(NM+'.Settings', in_signature='', out_signature='ao')
    def ListConnections(self):
        return [ROOT+'/Settings/'+str(i) for i in range(10,42)]+[ROOT+'/Settings/2']

    @dbus.service.method(NM+'.Settings', in_signature='s', out_signature='o')
    def GetConnectionByUuid(self, uuid):
        if uuid=='00000000-0000-4000-8000-000000000002':
            return ROOT+'/Settings/2'
        if uuid==state.get('candidate') and (state['active'] or state['saved']):
            return ROOT+'/Settings/1'
        raise dbus.DBusException('fixture profile is absent',name=NM+'.Settings.InvalidConnection')

class Time(dbus.service.Object):
    @dbus.service.method('org.freedesktop.DBus.Properties', in_signature='s', out_signature='a{sv}')
    def GetAll(self, interface): return {'Timezone':'UTC','NTPSynchronized':dbus.Boolean(False)}
    @dbus.service.method('org.freedesktop.timedate1', in_signature='xbb', out_signature='')
    def SetTime(self, usec, relative, interactive):
        assert not state['ntp'] and not relative and not interactive and usec>1577836800000000
        record('set-time',time_usec=int(usec))

class System(dbus.service.Object):
    @dbus.service.method('org.freedesktop.systemd1.Manager', in_signature='s', out_signature='o')
    def GetUnit(self, unit):
        assert unit=='ntp.service'
        if not state['ntp']:
            raise dbus.DBusException('fixture unit not loaded', name='org.freedesktop.systemd1.NoSuchUnit')
        return '/org/freedesktop/systemd1/unit/ntp_2eservice'
    @dbus.service.method('org.freedesktop.systemd1.Manager', in_signature='s', out_signature='o')
    def LoadUnit(self, unit):
        assert unit=='ntp.service'
        if not state['ntp']:
            record('load-inactive-ntp')
        return '/org/freedesktop/systemd1/unit/ntp_2eservice'
    @dbus.service.method('org.freedesktop.systemd1.Manager', in_signature='ss', out_signature='o')
    def StartUnit(self, unit, mode):
        assert unit=='ntp.service' and mode=='replace'
        record('start-ntp',ntp=True);return '/org/freedesktop/systemd1/job/1'
    @dbus.service.method('org.freedesktop.systemd1.Manager', in_signature='ss', out_signature='o')
    def StopUnit(self, unit, mode):
        assert unit=='ntp.service' and mode=='replace'
        record('stop-ntp',ntp=False);return '/org/freedesktop/systemd1/job/2'
    @dbus.service.method('org.freedesktop.systemd1.Manager', in_signature='ss', out_signature='o')
    def RestartUnit(self, unit, mode):
        assert unit=='ntp.service' and mode=='replace'
        record('restart-ntp',ntp=True);return '/org/freedesktop/systemd1/job/3'
    @dbus.service.method('org.freedesktop.systemd1.Manager', in_signature='ss', out_signature='o')
    def TryRestartUnit(self, unit, mode):
        assert unit=='ntp.service' and mode=='replace'
        record('restart-ntp' if state['ntp'] else 'skip-restart-ntp')
        return '/org/freedesktop/systemd1/job/3'
    @dbus.service.method('org.freedesktop.systemd1.Manager', in_signature='asbb', out_signature='ba(sss)')
    def EnableUnitFiles(self, units, runtime, force):
        assert list(units)==['ntp.service'] and not runtime
        record('enable-ntp');return True,[]
    @dbus.service.method('org.freedesktop.systemd1.Manager', in_signature='asb', out_signature='a(sss)')
    def DisableUnitFiles(self, units, runtime):
        assert list(units)==['ntp.service'] and not runtime
        record('disable-ntp');return []

class Unit(dbus.service.Object):
    @dbus.service.method('org.freedesktop.DBus.Properties', in_signature='s', out_signature='a{sv}')
    def GetAll(self, interface):
        if not state['ntp'] and faults().get('timeQueryAfterStop'):
            raise dbus.DBusException('fixture could not query stopped service', name='org.freedesktop.DBus.Error.Failed')
        return {'LoadState':'loaded','ActiveState':'active' if state['ntp'] else 'inactive'}

objects = [Manager(bus, ROOT), Device(1,'eth-test',1), Device(2,'p2p0',2), Device(3,'usb1',1),
           Device(4,'wlan0',2),AccessPoint(bus,ROOT+'/AccessPoint/1'),AccessPoint(bus,ROOT+'/AccessPoint/2'),
           Active(bus,ROOT+'/ActiveConnection/1'), Active(bus,ROOT+'/ActiveConnection/2'), Connection(bus,ROOT+'/Settings/1'),
           Connection(bus,ROOT+'/Settings/2'),Settings(bus,ROOT+'/Settings'),Time(bus,'/org/freedesktop/timedate1'),
           System(bus,'/org/freedesktop/systemd1'),Unit(bus,'/org/freedesktop/systemd1/unit/ntp_2eservice')]
objects.append(Device(5,'eth1',1))
objects.extend(AccessPoint(bus,ROOT+'/AccessPoint/'+str(i)) for i in range(3,34))
objects.extend(Connection(bus,ROOT+'/Settings/'+str(i)) for i in range(10,42))
record('ready')
GLib.MainLoop().run()
