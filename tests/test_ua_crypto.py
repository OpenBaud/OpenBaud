"""Independent cryptography backend oracle; test dependency only, never linked."""
import hashlib,json,os,subprocess,sys,tempfile
from pathlib import Path
from cryptography.hazmat.primitives.asymmetric import rsa,padding
from cryptography.hazmat.primitives import hashes,serialization

def main():
    binary=str(Path(sys.argv[1]).resolve());groups=[]
    with tempfile.TemporaryDirectory(prefix='ua-crypto-') as tmp:
        root=Path(tmp);keyfile=root/'key.pem';inp=root/'input';out=root/'output';entropy=root/'entropy'
        def run(op,data,modern=1,ok=True):
            inp.write_bytes(data);entropy.write_bytes(os.urandom(32768))
            if out.exists():out.unlink()
            p=subprocess.run([binary,op,str(keyfile),str(inp),str(entropy),str(out),str(modern)],capture_output=True,timeout=120)
            assert p.returncode==(0 if ok else 2),(op,p.returncode,p.stdout,p.stderr)
            assert out.exists()==ok
            return out.read_bytes() if ok else b''
        for bits in (2048,3072,4096):
            key=rsa.generate_private_key(65537,bits)
            keyfile.write_bytes(key.private_bytes(serialization.Encoding.PEM,serialization.PrivateFormat.PKCS8,serialization.NoEncryption()))
            for data in (b'',b'abc',b'a'*1000,os.urandom(8192)):
                assert run('sha1',data)==hashlib.sha1(data).digest()
            for modern in (0,1):
                h=hashes.SHA256() if modern else hashes.SHA1();scheme=padding.OAEP(padding.MGF1(h),h,None)
                for n in (0,1,bits//8-2*h.digest_size-2):
                    plain=os.urandom(n);cipher=run('seal',plain,modern)
                    assert key.decrypt(cipher,scheme)==plain
                    cipher=key.public_key().encrypt(plain,scheme);assert run('open',cipher,modern)==plain
                    mutated=bytearray(cipher);mutated[len(mutated)//2]^=0x80;run('open',bytes(mutated),modern,False)
                run('seal',b'x'*(bits//8-2*h.digest_size-1),modern,False)
                run('open',b'\xff'*(bits//8),modern,False)
                groups.append(f'RSA-{bits} OAEP SHA{256 if modern else 1} bidirectional/boundaries/corruption')
            message=os.urandom(1024);pss=padding.PSS(padding.MGF1(hashes.SHA256()),32)
            sig=run('sign',message);key.public_key().verify(sig,message,pss,hashes.SHA256())
            sig=key.sign(message,pss,hashes.SHA256());digest=hashlib.sha256(message).digest()
            run('verify',digest+sig);run('verify',bytes([digest[0]^1])+digest[1:]+sig,ok=False)
            sig=key.sign(message,padding.PSS(padding.MGF1(hashes.SHA256()),20),hashes.SHA256());run('verify',digest+sig,ok=False)
            key.public_key().verify(run('pkcs1',message),message,padding.PKCS1v15(),hashes.SHA256())
            groups.append(f'RSA-{bits} PSS bidirectional/salt/digest plus existing PKCS1 regression')
    print(json.dumps({'ok':True,'groups':groups,'count':len(groups)},indent=2))
if __name__=='__main__':main()
