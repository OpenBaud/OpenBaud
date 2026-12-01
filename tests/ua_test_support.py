"""Test-only independent certificates and TCP-to-C-core bridge."""
import asyncio,datetime,ipaddress,os,struct,time
from pathlib import Path
from cryptography import x509
from cryptography.hazmat.primitives import hashes,serialization
from cryptography.hazmat.primitives.asymmetric import rsa
from cryptography.x509.oid import NameOID,ExtendedKeyUsageOID

def credentials(root,name,uri,bits=2048):
    root=Path(root);key=rsa.generate_private_key(65537,bits);now=datetime.datetime.now(datetime.timezone.utc)
    subject=x509.Name([x509.NameAttribute(NameOID.COMMON_NAME,name)])
    cert=(x509.CertificateBuilder().subject_name(subject).issuer_name(subject).public_key(key.public_key())
          .serial_number(x509.random_serial_number()).not_valid_before(now-datetime.timedelta(minutes=5))
          .not_valid_after(now+datetime.timedelta(days=2)).add_extension(x509.BasicConstraints(ca=False,path_length=None),True)
          .add_extension(x509.KeyUsage(True,True,True,True,False,False,False,False,False),True)
          .add_extension(x509.ExtendedKeyUsage([ExtendedKeyUsageOID.SERVER_AUTH,ExtendedKeyUsageOID.CLIENT_AUTH]),False)
          .add_extension(x509.SubjectAlternativeName([x509.UniformResourceIdentifier(uri),x509.DNSName('localhost'),x509.IPAddress(ipaddress.ip_address('127.0.0.1'))]),False)
          .sign(key,hashes.SHA256()))
    der=root/(name+'.der');pem=root/(name+'.pem');der.write_bytes(cert.public_bytes(serialization.Encoding.DER))
    pem.write_bytes(key.private_bytes(serialization.Encoding.PEM,serialization.PrivateFormat.PKCS8,serialization.NoEncryption()))
    return der,pem

class CoreBridge:
    def __init__(self,args):self.args=args;self.errors=[];self.tasks=set();self.frames=[]
    async def accept(self,reader,writer):
        task=asyncio.current_task();self.tasks.add(task)
        proc=await asyncio.create_subprocess_exec(*map(str,self.args),stdin=asyncio.subprocess.PIPE,stdout=asyncio.subprocess.PIPE,stderr=asyncio.subprocess.PIPE)
        queue=asyncio.Queue()
        async def receive():
            try:
                while True:
                    header=await reader.readexactly(8);n=struct.unpack_from('<I',header,4)[0]
                    if not 8<=n<=8192:raise ValueError(f'invalid frame size {n}')
                    frame=header+await reader.readexactly(n-8);self.frames.append(frame[:4].decode('ascii','replace'));await queue.put(frame)
            except (asyncio.IncompleteReadError,ConnectionError):await queue.put(None)
        receiver=asyncio.create_task(receive())
        try:
            while True:
                try:frame=await asyncio.wait_for(queue.get(),.025)
                except asyncio.TimeoutError:frame=b''
                if frame is None:break
                proc.stdin.write(struct.pack('<IQQ',len(frame),int(time.monotonic()*1000),int(time.time()*1000))+frame);await proc.stdin.drain()
                size=struct.unpack('<I',await proc.stdout.readexactly(4))[0]
                if size:
                    output=await proc.stdout.readexactly(size);writer.write(output);await writer.drain()
                if frame[:3]==b'CLO':break
        except (Exception,) as exc:
            self.errors.append(repr(exc))
        finally:
            receiver.cancel();await asyncio.gather(receiver,return_exceptions=True)
            if proc.stdin:proc.stdin.close()
            try:await asyncio.wait_for(proc.wait(),5)
            except asyncio.TimeoutError:proc.kill();await proc.wait()
            stderr=(await proc.stderr.read()).decode(errors='replace')
            if proc.returncode:self.errors.append((proc.returncode,stderr))
            writer.close();await writer.wait_closed();self.tasks.discard(task)

