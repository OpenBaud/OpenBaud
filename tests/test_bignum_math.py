"""Compare Montgomery products against Python integers at carry/width edges."""
import argparse,hashlib,json,pathlib,random,subprocess
def main():
    p=argparse.ArgumentParser();p.add_argument('oracle',type=pathlib.Path);p.add_argument('--json',type=pathlib.Path);args=p.parse_args()
    rng=random.Random(0x20261019);cases=[]
    for words in (1,2,3,7,8,16,24,32,33,48,64,65,96,128):
        for modulus in ((1<<(32*words))-1,(1<<(32*words-1))+1,(1<<(32*words-31))+1 if words>1 else 3):
            for a,b in ((0,0),(1,1),(modulus-1,modulus-1),(modulus-2,modulus-1),(modulus//2,modulus//2),(rng.randrange(modulus),rng.randrange(modulus))):cases.append((modulus,a,b))
        for _ in range(12):
            modulus=rng.getrandbits(words*32)|1|(1<<(words*32-1));cases.append((modulus,rng.randrange(modulus),rng.randrange(modulus)))
    def hx(n):return n.to_bytes(max(1,(n.bit_length()+7)//8),'big').hex()
    wire=''.join(' '.join(map(hx,c))+'\n' for c in cases)
    done=subprocess.run([str(args.oracle.resolve())],input=wire,text=True,capture_output=True,timeout=180)
    assert done.returncode==0,(done.returncode,done.stderr[-2000:]);rows=done.stdout.splitlines();assert len(rows)==len(cases)
    for i,(row,(modulus,a,b)) in enumerate(zip(rows,cases)):
        words=(modulus.bit_length()+31)//32
        actual=[int(v,16) for v in row.split()];assert actual==[a*b%modulus]*3+[a*a%modulus,a,pow(2,64*words,modulus)],(i,modulus,a,b,actual)
    result=dict(ok=True,cases=len(cases),assertions=len(cases)*6,inputSha256=hashlib.sha256(wire.encode()).hexdigest(),oracleSha256=hashlib.sha256(args.oracle.read_bytes()).hexdigest(),sourceSha256=hashlib.sha256(pathlib.Path(__file__).read_bytes()).hexdigest(),scope='Independent Python integer results; all-zero/max-carry operands, non-full leading limbs, odd widths through 4096 bits, left/right/both input-output aliases, Montgomery conversion roundtrip and canonical R-squared.')
    if args.json:args.json.write_text(json.dumps(result,indent=2)+'\n',encoding='utf-8')
    print(json.dumps(result))
if __name__=='__main__':main()
