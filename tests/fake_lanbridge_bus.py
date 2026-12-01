#!/usr/bin/env python3
"""NM/resolved wire contract on a private bus inside a verified disposable netns."""
from pathlib import Path
import json,os,socket,subprocess
import dbus,dbus.service
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib
assert os.readlink('/proc/self/ns/net')!=os.readlink('/proc/1/ns/net')
DBusGMainLoop(set_as_default=True)
root=Path(os.environ['GW_TEST_LB_ROOT']);address=os.environ['GW_TEST_DBUS_ADDRESS']
assert address!='unix:path=/run/dbus/system_bus_socket'
bus=dbus.bus.BusConnection(address);NM='org.freedesktop.NetworkManager';NP='/org/freedesktop/NetworkManager';PROP='org.freedesktop.DBus.Properties'
names=[dbus.service.BusName(NM,bus),dbus.service.BusName('org.freedesktop.resolve1',bus)]
profiles={};objects=[];managed={'eth9':True,'br0':True};active={};generation=0
def record(event):
    with (root/'bus-events').open('a') as f:f.write(event+'\n')
class Missing(dbus.DBusException):_dbus_error_name=NM+'.Settings.InvalidConnection'
class Device(dbus.service.Object):
    def __init__(self,iface,index):super().__init__(bus,NP+'/Devices/'+str(index));self.iface=iface
    @dbus.service.method(PROP,in_signature='ss',out_signature='v')
    def Get(self,interface,key):
        assert interface==NM+'.Device'
        if key=='Managed':return dbus.Boolean(managed[self.iface])
        assert key=='ActiveConnection';return dbus.ObjectPath(next(iter(active),'/')) if self.iface=='br0' else dbus.ObjectPath('/')
    @dbus.service.method(PROP,in_signature='ssv',out_signature='')
    def Set(self,interface,key,value):
        assert interface==NM+'.Device' and key=='Managed';managed[self.iface]=bool(value);record('managed '+self.iface+' '+str(bool(value)))
class Profile(dbus.service.Object):
    def __init__(self,path,settings):super().__init__(bus,path);self.settings=settings;self.path=path
    @dbus.service.method(NM+'.Settings.Connection',in_signature='',out_signature='a{sa{sv}}')
    def GetSettings(self):return self.settings
    @dbus.service.method(NM+'.Settings.Connection',in_signature='',out_signature='')
    def Delete(self):
        assert not active
        record('delete '+self.settings['connection']['uuid']);profiles.pop(str(self.settings['connection']['uuid']),None);self.remove_from_connection()
class Active(dbus.service.Object):
    def __init__(self,path,profile):super().__init__(bus,path);self.profile=profile
    @dbus.service.method(PROP,in_signature='s',out_signature='a{sv}')
    def GetAll(self,interface):
        assert interface==NM+'.Connection.Active'
        uuid=str(self.profile.settings['connection']['uuid'])
        if (root/'dhcp-foreign').exists():uuid='11111111-2222-3333-4444-555555555555'
        return {'Uuid':uuid,'Connection':dbus.ObjectPath(self.profile.path),'State':dbus.UInt32(2)}
class Manager(dbus.service.Object):
    @dbus.service.method(NM,in_signature='s',out_signature='o')
    def GetDeviceByIpIface(self,iface):
        assert iface in ('eth9','br0');return NP+'/Devices/'+('9' if iface=='eth9' else '10')
    @dbus.service.method(NM,in_signature='ooo',out_signature='o')
    def ActivateConnection(self,connection,device,specific):
        global generation
        assert device==NP+'/Devices/10' and specific=='/' and managed['br0']
        assert not active
        profile=next(p for p in profiles.values() if p.path==connection)
        record('activate '+profile.settings['connection']['uuid']);generation+=1
        path=NP+'/ActiveConnection/'+str(generation);active[path]=Active(path,profile)
        subprocess.run(['ip','addr','add','172.30.42.2/24','dev','br0'],check=True)
        return path
    @dbus.service.method(NM,in_signature='o',out_signature='')
    def DeactivateConnection(self,path):
        assert str(path) in active;active.pop(str(path)).remove_from_connection();record('deactivate')
        subprocess.run(['ip','addr','del','172.30.42.2/24','dev','br0'],check=True)
class Settings(dbus.service.Object):
    @dbus.service.method(NM+'.Settings',in_signature='s',out_signature='o')
    def GetConnectionByUuid(self,uuid):
        if str(uuid) not in profiles:raise Missing('not found')
        return profiles[str(uuid)].path
    @dbus.service.method(NM+'.Settings',in_signature='a{sa{sv}}',out_signature='o',async_callbacks=('reply','error'))
    def AddConnectionUnsaved(self,settings,reply,error):
        global generation
        assert not settings['connection']['autoconnect'] and settings['connection']['type']=='bridge'
        assert settings['connection']['interface-name']=='br0' and not settings['bridge']['stp']
        assert settings['ipv4']['method']=='auto' and settings['ipv6']['method']=='disabled'
        for key in ('never-default','ignore-auto-routes','ignore-auto-dns'):assert settings['ipv4'][key]
        uuid=str(settings['connection']['uuid']);assert uuid not in profiles
        assert json.loads((root/'gw-native-dhcp.json').read_text())['uuid']==uuid
        generation+=1;path=NP+'/Settings/'+str(generation);profiles[uuid]=Profile(path,settings);record('create '+uuid)
        if (root/'dhcp-delay-add').exists():GLib.timeout_add(9000,lambda:reply(path) or False)
        else:reply(path)
class Resolved(dbus.service.Object):
    @dbus.service.method('org.freedesktop.resolve1.Manager',in_signature='isit',out_signature='a(iiay)st')
    def ResolveHostname(self,index,host,family,flags):
        assert host=='hub.example' and family==socket.AF_INET and flags==0
        record('resolve '+host);return [(0,socket.AF_INET,dbus.ByteArray(socket.inet_aton('127.0.0.1')))],host,dbus.UInt64(0)
objects=[Manager(bus,NP),Settings(bus,NP+'/Settings'),Device('eth9',9),Device('br0',10),Resolved(bus,'/org/freedesktop/resolve1')]
(root/'bus-ready').write_text('ready');GLib.MainLoop().run()
