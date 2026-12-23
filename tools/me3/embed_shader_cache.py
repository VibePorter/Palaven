"""embed_shader_cache.py <shader_cache.cpp>: PC build only (2026-12-23). Moves the big byte arrays of the generated shader_cache.cpp into
.bin files next to it and includes them with #embed, so clang does not run out of memory (a 1.2 GB list of numbers). Same bytes.
Run after every PC shader pass, before 'cmake --build'. Checks every array against its declared size / count."""
import re,sys,os,mmap,numpy as np
p=sys.argv[1]; d=os.path.dirname(p); out=[]; n=0
f=open(p,'rb'); m=mmap.mmap(f.fileno(),0,access=mmap.ACCESS_READ); pos=0
R=re.compile(rb'((?:const\s+)?(?:uint8_t|unsigned char)\s+(\w+)\s*\[[^\]]*\]\s*=\s*\{)')
while True:
    k=R.search(m,pos)
    if not k: out.append(m[pos:]); break
    e=m.find(b'}',k.end()); body=m[k.end():e]
    if len(body)<1<<20: out.append(m[pos:e]); pos=e; continue
    data=bytearray(); i=0; L=len(body)
    while i<L:                      # 16 MB pieces cut at a comma
        j=body.rfind(b',',i,min(L,i+(16<<20)))+1 if i+(16<<20)<L else L
        t=np.frombuffer(body[i:j].rstrip()+(b'' if body[i:j].rstrip()[-1:]==b',' else b','),np.uint8); c=np.flatnonzero(t==44); g=t.astype(np.int16)-48
        w=np.diff(c,prepend=-1)-1; assert w.min()>=1 and w.max()<=3 and ((g>=0)&(g<=9)).sum()==len(t)-len(c)   # decimal numbers and commas only
        v=g[c-1]+10*np.where(w>1,g[c-2],0)+100*np.where(w>2,g[c-3],0); assert v.max()<256
        data+=v.astype(np.uint8).tobytes(); i=j
    name=k[2].decode()+'.bin'; open(os.path.join(d,name),'wb').write(data); n+=1
    print(name,len(data),'bytes, first',data[:8].hex(),'last',data[-8:].hex())
    out.append(m[pos:k.end()]+b'\n#embed "'+name.encode()+b'"\n'); pos=e
m.close(); f.close()
T=b''.join(out)
for a,b in ((b'g_compressedDxilCache',b'g_dxilCacheCompressedSize'),(b'g_compressedSpirvCache',b'g_spirvCacheCompressedSize')):
    want=int(re.search(b+rb' = (\d+)',T)[1]); have=os.path.getsize(os.path.join(d,a.decode()+'.bin')); print(a.decode(),'declared',want,'have',have)
    if want!=have: sys.exit('size differs: file left alone')
if not n: sys.exit('no big array found (already done?)')
open(p,'wb').write(b''.join(out)); print('written, now',os.path.getsize(p),'bytes')
