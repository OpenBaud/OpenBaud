#!/usr/bin/env python3
"""Independent OpenSSL/Python client against the self-authored TLS Server.
Loopback and temporary test identities only; no production service/config."""
import argparse, base64, concurrent.futures, hashlib, json, os, pathlib, socket, ssl, struct, subprocess, tempfile, time
from test_secure_mqtt import create_ca,issue,command
ROOT=pathlib.Path(__file__).resolve().parents[1]
def context(ca):
    c=ssl.create_default_context(cafile=str(ca));c.minimum_version=c.maximum_version=ssl.TLSVersion.TLSv1_2
    c.set_ciphers('ECDHE-RSA-AES128-GCM-SHA256');c.set_ecdh_curve('prime256v1');return c
def exact(stream,size):
    out=bytearray()
    while len(out)<size:
        chunk=stream.recv(size-len(out));assert chunk,'truncated TLS echo';out+=chunk
    return bytes(out)
def hello(ems=True,duplicate=False,bad_group=False):
    # RFC 5246/7627/5746 initial ClientHello. Deliberate legacy record version.
    ext=bytes.fromhex('000a000400020017000b00020100000d000400020401ff01000100')
    if bad_group:ext=ext.replace(bytes.fromhex('00020017'),bytes.fromhex('00020018'))
    if ems:ext+=bytes.fromhex('00170000')
    if duplicate:ext+=bytes.fromhex('00170000')
    body=b'\x03\x03'+os.urandom(32)+b'\0'+bytes.fromhex('0002c02f0100')+struct.pack('!H',len(ext))+ext
    handshake=b'\x01'+len(body).to_bytes(3,'big')+body
    return b'\x16\x03\x01'+struct.pack('!H',len(handshake))+handshake
def elements(data):
    out=[];i=0
    while i<len(data):
        tag=data[i];n=data[i+1];i+=2
        if n&128:count=n&127;n=int.from_bytes(data[i:i+count],'big');i+=count
        out.append((tag,data[i:i+n]));i+=n
    assert i==len(data);return out
def corrupt_record(tls,host,port,finished=False):
    raw=socket.create_connection((host,port),timeout=8);raw.settimeout(8)
    incoming,outgoing=ssl.MemoryBIO(),ssl.MemoryBIO();stream=tls.wrap_bio(incoming,outgoing,server_hostname='localhost')
    altered=False
    try:
        while True:
            complete=False
            try:stream.do_handshake();complete=True
            except ssl.SSLWantReadError:pass
            data=outgoing.read()
            if finished and b'\x14\x03\x03\0\x01\x01' in data:
                data=data[:-1]+bytes([data[-1]^1]);altered=True
            if data:raw.sendall(data)
            if altered:break
            if complete:break
            chunk=raw.recv(32768);assert chunk;incoming.write(chunk)
        if not finished:
            stream.write(b'never-deliver-corrupted-application-data');data=outgoing.read();raw.sendall(data[:-1]+bytes([data[-1]^1]));altered=True
        assert altered
        try:response=raw.recv(32768);assert not response or response[0]==21,response[:8]
        except ConnectionResetError:pass
    finally:raw.close()
def main():
    p=argparse.ArgumentParser();p.add_argument('--server',type=pathlib.Path,default=ROOT/'tools/tls_server_probe');p.add_argument('--rsa',type=pathlib.Path,default=ROOT/'tests/test_proto_rsa');p.add_argument('--json',type=pathlib.Path);p.add_argument('--limits-only',action='store_true');args=p.parse_args();results=[]
    def passed(name,**details):results.append({'case':name,'passed':True,**details});print('PASS '+name,flush=True)
    with tempfile.TemporaryDirectory(prefix='gw-tls-server-') as folder:
        root=pathlib.Path(folder);ca,ca_key=create_ca(root,'root');leaf,key=issue(root,'server',ca,ca_key,san='DNS:localhost,IP:127.0.0.1,IP:::1')
        if args.limits_only:
            limits(args,leaf,key,ca_key,passed,ca)
            report={'ok':True,'cases':len(results),'results':results}
            if args.json:args.json.write_text(json.dumps(report,indent=2)+'\n',encoding='utf-8')
            print(json.dumps({'ok':True,'cases':len(results)}),flush=True);return
        # Deterministic PKCS#1 SHA256 signatures must equal an independent oracle
        # even though every private operation uses a fresh multiplicative blind.
        message=root/'message';message.write_bytes(b'pure c server signing')
        for bits in (2048,2080,3072,4096):
            pem=key if bits==2048 else root/('rsa%d.pem'%bits)
            if bits!=2048:command('openssl','genpkey','-algorithm','RSA','-pkeyopt','rsa_keygen_bits:%d'%bits,'-out',pem)
            pkcs8=root/'pkcs8.der';command('openssl','pkcs8','-in',pem,'-topk8','-nocrypt','-outform','DER','-out',pkcs8)
            pkcs1=elements(elements(pkcs8.read_bytes())[0][1])[2][1]
            timings=[]
            for traditional in (False,True):
                file=root/('import%d-%s.pem'%(bits,traditional));der=root/'key.der';label='RSA PRIVATE KEY' if traditional else 'PRIVATE KEY'
                der.write_bytes(pkcs1 if traditional else pkcs8.read_bytes());encoded=base64.b64encode(der.read_bytes()).decode()
                file.write_text('-----BEGIN '+label+'-----\n'+'\n'.join(encoded[i:i+64] for i in range(0,len(encoded),64))+'\n-----END '+label+'-----\n',encoding='ascii')
                result=subprocess.run([str(args.rsa),str(file),str(der)],capture_output=True,text=True,timeout=120)
                assert result.returncode==0,(result.returncode,result.stderr[-3000:]);value=json.loads(result.stdout)
                expected=root/'expected.sig';command('openssl','dgst','-sha256','-sign',pem,'-out',expected,message)
                assert bytes.fromhex(value['signature'])==expected.read_bytes() and value['bits']==bits
                timings.append(value['sign_ms'])
            passed('RSA %d PKCS#1/PKCS#8, blinded signatures, entropy refusal, clone lifetime, DER boundaries'%bits,sign_ms=timings)
        # Locate d in independent PKCS#1 DER and damage it while preserving
        # canonical ASN.1 and its public key. The signer must not release it.
        fields=elements(pkcs1);contents=elements(fields[0][1])
        for index,name in enumerate(('n','e','d','p','q','dp','dq','qInverse'),1):
            value=contents[index][1];fault=bytearray(pkcs1);where=pkcs1.index(value);fault[where+len(value)//2]^=2
            fault_file=root/'fault.der';fault_file.write_bytes(fault)
            checked=subprocess.run([str(args.rsa),str(pem),str(fault_file),'--fault'],capture_output=True,text=True,timeout=60)
            assert checked.returncode==0,(name,checked.stderr)
        passed('all 8 private key components checked; computed CRT faults cannot release signatures')
        for family,host in [('ipv4','127.0.0.1'),('ipv6','::1')]:
            child=subprocess.Popen([str(args.server),str(leaf),str(key),family,'120'],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
            port=json.loads(child.stdout.readline())['port'];tls=context(ca)
            def connect(name='localhost'):
                raw=socket.create_connection((host,port),timeout=30);raw.settimeout(30)
                try:return tls.wrap_socket(raw,server_hostname=name)
                except BaseException:raw.close();raise
            try:
                stream=connect(host);assert stream.version()=='TLSv1.2' and stream.cipher()[0]=='ECDHE-RSA-AES128-GCM-SHA256'
                payload=bytes(range(256))*160
                for i in range(0,len(payload),1024):stream.sendall(payload[i:i+1024]);assert exact(stream,min(1024,len(payload)-i))==payload[i:i+1024]
                plain=stream.unwrap();plain.close();passed(family+' certificate identity, binary records, partial writes and close_notify')
                stream=connect();stream.sendall(b'server-close');assert stream.recv(1)==b'';plain=stream.unwrap();plain.close()
                passed(family+' server-initiated close_notify completes peer response')
                def exchange(index):
                    stream=connect();value=hashlib.sha256(str(index).encode()).digest()*8;stream.sendall(value);assert exact(stream,len(value))==value
                    return stream
                with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:streams=list(pool.map(exchange,range(24)))
                tasks=int(pathlib.Path('/proc/%d/status'%child.pid).read_text().split('Threads:')[1].split()[0]);assert tasks==3,tasks
                for i,stream in enumerate(streams):stream.sendall(bytes([i]));assert exact(stream,1)==bytes([i]);stream.close()
                passed(family+' 24 concurrent clients with one owner and two shared workers',threads=tasks)
                try:connect('incorrect.example.test')
                except ssl.SSLCertVerificationError:pass
                else:raise AssertionError('wrong server identity accepted')
                passed(family+' independent client rejects wrong server identity')
                corrupt_record(tls,host,port,finished=True);passed(family+' altered client Finished rejected before opening')
                corrupt_record(tls,host,port);passed(family+' altered encrypted application record rejected')
                for name,data in [('missing-EMS',hello(ems=False)),('duplicate-extension',hello(duplicate=True)),('unsupported-curve',hello(bad_group=True)),('oversized-record',b'\x16\x03\x03\xff\xff')]:
                    raw=socket.create_connection((host,port),timeout=3);raw.settimeout(3);raw.sendall(data)
                    try:reply=raw.recv(16384);assert not reply or reply[0]==21
                    except ConnectionResetError:pass
                    finally:raw.close()
                    passed(family+' '+name+' rejected')
                # Disconnect after valid ClientHello while the signing job runs.
                for _ in range(8):
                    raw=socket.create_connection((host,port),timeout=3);raw.sendall(hello());time.sleep(.003);raw.close()
                stream=connect();stream.sendall(b'after-stale-work');assert exact(stream,16)==b'after-stale-work';stream.close()
                passed(family+' closed handshake jobs do not affect reused connections')
            finally:
                out,err=child.communicate(input='stop\n',timeout=40);assert child.returncode==0,(child.returncode,err[-5000:]);stats=json.loads(out)
            assert stats['opened']>=26 and stats['active_peak']>=24,stats
            assert stats['stale_jobs']+stats['cancelled_jobs']>=1,stats
            passed(family+' dynamic listener bounded resource counters',**stats)
        large_key=root/'rsa4096.pem';csr=root/'large.csr';large_leaf=root/'large.pem'
        command('openssl','req','-new','-key',large_key,'-out',csr,'-subj','/CN=large')
        command('openssl','x509','-req','-in',csr,'-CA',ca,'-CAkey',ca_key,'-CAcreateserial','-out',large_leaf,'-days','2','-sha256','-extfile',root/'server.ext')
        intermediate,intermediate_key=issue(root,'intermediate',ca,ca_key,ca=True,extra='1.2.3.4=ASN1:UTF8String:'+'a'*9000+'\n')
        long_leaf,long_key=issue(root,'long',intermediate,intermediate_key,extra='1.2.3.4=ASN1:UTF8String:'+'b'*9000+'\n')
        bundle=root/'bundle.pem';bundle.write_bytes(long_leaf.read_bytes()+intermediate.read_bytes())
        for name,certificate,private in [('RSA4096 TLS server',large_leaf,large_key),('certificate handshake split across TLS records',bundle,long_key)]:
            child=subprocess.Popen([str(args.server),str(certificate),str(private),'ipv4','120'],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
            port=json.loads(child.stdout.readline())['port'];raw=socket.create_connection(('127.0.0.1',port),timeout=40);raw.settimeout(40)
            with context(ca).wrap_socket(raw,server_hostname='localhost') as stream:stream.sendall(b'large-handshake');assert exact(stream,15)==b'large-handshake'
            out,err=child.communicate(input='stop\n',timeout=30);assert child.returncode==0,err;assert json.loads(out)['opened']==1;passed(name)
        # Mismatched private key is rejected before any listening socket exists.
        limits(args,leaf,key,ca_key,passed,ca)
    report={'ok':True,'cases':len(results),'results':results}
    if args.json:args.json.write_text(json.dumps(report,indent=2)+'\n',encoding='utf-8')
    print(json.dumps({'ok':True,'cases':len(results)}),flush=True)
def limits(args,leaf,key,ca_key,passed,ca):
    bad=subprocess.run([str(args.server),str(leaf),str(ca_key)],capture_output=True,text=True,timeout=30)
    assert bad.returncode==3 and not bad.stdout;passed('certificate/private key mismatch refused before listening')
    bad=subprocess.run([str(args.server),str(leaf),str(key),'quota'],capture_output=True,text=True,timeout=30)
    assert bad.returncode==3 and not bad.stdout;passed('insufficient memory reservation refused before listening')
    child=subprocess.Popen([str(args.server),str(leaf),str(key),'short','20'],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
    port=json.loads(child.stdout.readline())['port'];idle=[socket.create_connection(('127.0.0.1',port),timeout=3) for _ in range(20)]
    try:
        time.sleep(2.8)
        for raw in idle:raw.settimeout(3);assert raw.recv(1)==b''
        out,err=child.communicate(input='stop\n',timeout=30);assert child.returncode==0,err;stats=json.loads(out)
        assert stats['accepted']==stats['closed']==20 and stats['active_peak']==16 and stats['opened']==0,stats
        passed('16-handshake admission cap and absolute handshake timeout release idle peers',**stats)
    finally:
        for raw in idle:raw.close()
    child=subprocess.Popen([str(args.server),str(leaf),str(key),'fd-pressure','60'],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
    port=json.loads(child.stdout.readline())['port'];raw=socket.create_connection(('127.0.0.1',port),timeout=3)
    def cpu():
        values=pathlib.Path('/proc/%d/stat'%child.pid).read_text().split();return (int(values[13])+int(values[14]))/os.sysconf('SC_CLK_TCK')
    try:
        before=cpu();time.sleep(.45);used=cpu()-before;assert used<.2,('accept spun under EMFILE',used)
        child.stdin.write('release\n');child.stdin.flush();raw.close()
        socket_plain=socket.create_connection(('127.0.0.1',port),timeout=30);socket_plain.settimeout(30)
        tls=context(ca).wrap_socket(socket_plain,server_hostname='localhost');tls.sendall(b'fd-reuse');assert exact(tls,8)==b'fd-reuse';tls.unwrap().close()
        out,err=child.communicate(input='stop\n',timeout=30);assert child.returncode==0,err;stats=json.loads(out)
        assert stats['rejected']>=1 and stats['opened']==1,stats
        passed('FD exhaustion pauses accept without spinning and recovers after descriptors are released',cpu_seconds=used,**stats)
    finally:
        raw.close()
        if child.poll() is None:child.communicate(input='stop\n',timeout=30)
if __name__=='__main__':main()
