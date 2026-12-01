"""Real kernel transport, isolated network namespace, private D-Bus and HTTP.
The Unix datagram proxy injects delays/errors into actual Linux netlink replies.
No system bus, gateway interfaces, keys or service units are used by this rig.
"""
from pathlib import Path
import heapq, http.server, json, os, selectors, shutil, socket, struct, subprocess, threading, time

def ip(*args):
    return subprocess.check_output(['ip',*args],text=True)

class Rig:
    def __init__(self,root):
        assert os.readlink('/proc/self/ns/net')!=os.readlink('/proc/1/ns/net'), 'run with unshare -n'
        self.root=root;self.running=True;self.error=None;self.queue=[];self.serial=0;self.clients={};self.mutations=[]
        ip('link','set','lo','up')
        for name in ('eth0','eth9'):ip('link','add',name,'type','dummy')
        ip('addr','add','198.18.0.1/24','dev','eth0');ip('link','set','eth0','up')
        self.selector=selectors.DefaultSelector();self.sockets=[]
        for name,protocol in (('route',0),('generic',16),('probe',None)):
            sock=socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM);sock.bind(str(root/(name+'.sock')));sock.setblocking(False)
            self.selector.register(sock,selectors.EVENT_READ,(name,protocol));self.sockets.append(sock)
        self.sync()
        self.thread=threading.Thread(target=self.loop,daemon=True);self.thread.start()
        self.daemon=subprocess.Popen(['dbus-daemon','--session','--nofork','--print-address=1'],stdout=subprocess.PIPE,text=True)
        self.bus=self.daemon.stdout.readline().strip();assert self.bus.startswith('unix:')
        env=dict(os.environ,GW_TEST_DBUS_ADDRESS=self.bus,GW_TEST_LB_ROOT=str(root))
        self.nm=subprocess.Popen(['python3',str(Path(__file__).with_name('fake_lanbridge_bus.py'))],env=env,stderr=subprocess.PIPE)
        until=time.monotonic()+5
        while not (root/'bus-ready').exists():
            assert self.nm.poll() is None, self.nm.stderr.read().decode()
            assert time.monotonic()<until;time.sleep(.05)
        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(handler):
                if (root/'http-fail').exists():handler.send_error(404);return
                assert handler.path.startswith('/provision?pubkey=')
                data=(root/'package.json').read_bytes()
                handler.send_response(200);handler.send_header('Content-Length',str(len(data)));handler.end_headers();handler.wfile.write(data)
            def log_message(*args):pass
        self.http=http.server.ThreadingHTTPServer(('127.0.0.1',0),Handler)
        self.httpthread=threading.Thread(target=self.http.serve_forever,daemon=True);self.httpthread.start()
        trust=json.loads((root/'trust.json').read_text());trust['provisionUrl']='http://127.0.0.1:%d/provision'%self.http.server_port
        (root/'trust.json').write_text(json.dumps(trust))
        (root/'boot-id').write_text('test-boot-1\n')
        (root/'gw-native.json').write_text(json.dumps({'schema':1,'enabled':False,'autostart':False,'bootId':'test-boot-1','adopt':{}}))
        (root/'sysctls').mkdir()
        for key in ('iptables','ip6tables','arptables'):(root/'sysctls'/('bridge-nf-call-'+key)).write_text('1\n')
    def environment(self):
        return {'GW_LANBRIDGE_ROUTE_SOCKET':str(self.root/'route.sock'),'GW_LANBRIDGE_GENERIC_SOCKET':str(self.root/'generic.sock'),
            'GW_LANBRIDGE_PROBE_SOCKET':str(self.root/'probe.sock'),'GW_LANBRIDGE_BUS_ADDRESS':self.bus,
            'GW_LANBRIDGE_BOOT_FILE':str(self.root/'boot-id'),'GW_LANBRIDGE_LOCK':str(self.root/'owner.lock'),
            'GW_LANBRIDGE_SYSCTL_ROOT':str(self.root/'sysctls')}
    def sync(self):
        links=json.loads(ip('-j','link','show'));names={x['ifname'] for x in links}
        for name in ('wg0','vxlan-lb','br0'):
            directory=self.root/'sysfs'/name
            if name in names:directory.mkdir(parents=True,exist_ok=True)
            elif directory.exists():shutil.rmtree(directory)
        for name in ('eth9','eth0','vxlan-lb'):
            directory=self.root/'sysfs'/name
            if not directory.exists():continue
            master=directory/'master'
            if master.is_symlink():master.unlink()
            link=next((x for x in links if x['ifname']==name),{})
            if link.get('master')=='br0':master.symlink_to('../br0')
    def schedule(self,delay,fn,*args):
        self.serial+=1;heapq.heappush(self.queue,(time.monotonic()+delay,self.serial,fn,args))
    def loop(self):
        try:
            while self.running:
                while self.queue and self.queue[0][0]<=time.monotonic():
                    _,_,fn,args=heapq.heappop(self.queue);fn(*args)
                for key,_ in self.selector.select(.04):
                    sock=key.fileobj;kind,info=key.data
                    if kind=='backend':
                        data=sock.recv(65536);front,address=info
                        if len(data)>=16 and struct.unpack_from('H',data,4)[0]==2 and struct.unpack_from('i',data,16)[0]==0:self.sync()
                        try:front.sendto(data,address)
                        except (ConnectionRefusedError,FileNotFoundError):self.selector.unregister(sock);sock.close()
                    elif kind=='probe':
                        data,address=sock.recvfrom(65536)
                        if (self.root/'probe-silent').exists():continue
                        target=(self.root/'probe-target').read_text().strip() if (self.root/'probe-target').exists() else '100.64.0.1'
                        packet=bytearray(data);packet[0]=0;packet[2:4]=b'\0\0'
                        if (self.root/'probe-wrong-nonce').exists():packet[-1]^=1
                        total=sum(struct.unpack('!%dH'%(len(packet)//2),packet));total=(total&65535)+(total>>16);total=(total&65535)+(total>>16)
                        struct.pack_into('!H',packet,2,(~total)&65535)
                        header=struct.pack('!BBHHHBBH4s4s',0x45,0,20+len(packet),0,0,64,1,0,socket.inet_aton(target),socket.inet_aton('100.64.42.2'))
                        sock.sendto(header+packet,address)
                    else:
                        data,address=sock.recvfrom(65536);length,msg,flags,seq,pid=struct.unpack_from('IHHII',data)
                        if (kind=='route' and msg in (16,17,20,21,24,25)) or (kind=='generic' and msg!=16 and len(data)>16 and data[16]==1):self.mutations.append((kind,msg))
                        if msg==18 and (self.root/'broken-show').exists():sock.sendto(b'invalid-dump',address);continue
                        if msg==18 and (self.root/'interrupted-show').exists():sock.sendto(struct.pack('IHHIIi',20,3,0x10,seq,0,0),address);continue
                        if msg==18 and (self.root/'bad-error').exists():sock.sendto(struct.pack('IHHIIi',36,2,0,seq,0,-2147483648)+data[:16],address);continue
                        if msg==16 and flags&0x400 and (self.root/'fail-start').exists():
                            (self.root/'fail-start').unlink();sock.sendto(struct.pack('IHHIIi',36,2,0,seq,0,-5)+data[:16],address);continue
                        client=(kind,address)
                        if client not in self.clients:
                            back=socket.socket(socket.AF_NETLINK,socket.SOCK_RAW,info);back.bind((0,0));back.setblocking(False)
                            self.clients[client]=back;self.sockets.append(back);self.selector.register(back,selectors.EVENT_READ,('backend',(sock,address)))
                        back=self.clients[client]
                        delay=0
                        if msg==18 and (self.root/'slow-show').exists():delay=float((self.root/'slow-show').read_text())
                        if msg==16 and flags&0x400 and (self.root/'delay').exists():delay=float((self.root/'delay').read_text())
                        if msg==16 and not flags&0x400 and b'gw-agent:lanbridge:' in data and (self.root/'delay-rename').exists():delay=2
                        if delay:self.schedule(delay,back.sendto,data,(0,0))
                        else:back.sendto(data,(0,0))
        except BaseException as error:self.error=error
    def close(self):
        self.http.shutdown();self.http.server_close();self.httpthread.join(2)
        self.nm.terminate();_,err=self.nm.communicate(timeout=5);assert self.nm.returncode in (0,-15),err.decode()
        self.daemon.terminate();self.daemon.communicate(timeout=5)
        self.running=False;self.thread.join(3)
        for sock in self.sockets:sock.close()
        self.selector.close()
        if self.error:raise self.error
