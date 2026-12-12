import sys, struct, os, glob, time, hashlib
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from utoc import Toc
from ood import Oodle
from lib import read_chunk, parse_lib
FREQ={0:'VS',1:'MS',2:'AS',3:'PS',4:'GS',5:'CS',6:'RayGen',7:'RayMiss',8:'RayHitGroup',9:'RayCallable'}
def shaders(paks, ood, want=None):
    """yields (container, shaderHash20, freq, dxil bytes)"""
    for base in paks:
        t=Toc(base+'.utoc')
        libs=[k for k,x in enumerate(t.ids) if x[2]==8]
        if not libs: continue
        byId={(x[0],x[1],x[2]):k for k,x in enumerate(t.ids)}
        u=open(base+'.ucas','rb')
        for li in libs:
            L=parse_lib(read_chunk(t,u,li,ood))
            for g,(io,n,usz,csz) in enumerate(L['groups']):
                gid=L['groupIds'][g]; cid,idx,pad,typ=struct.unpack('<QHBB',gid)
                k=byId.get((cid,idx,typ))
                if k is None: continue
                raw=read_chunk(t,u,k,ood)
                data=raw if csz==usz else ood.dec(raw,usz)
                idxs=L['indices'][io:io+n]
                offs=sorted(((L['shaderEntries'][s]>>34)&0x3FFFFFFF, s) for s in idxs)
                for j,(off,s) in enumerate(offs):
                    end=offs[j+1][0] if j+1<len(offs) else usz
                    blob=data[off:end]
                    freq=L['shaderEntries'][s]&0xF
                    p=blob.find(b'DXBC')
                    dx=None
                    if p>=0 and p+28<=len(blob):
                        size=struct.unpack_from('<I',blob,p+24)[0]
                        if p+size<=len(blob): dx=blob[p:p+size]
                    yield (os.path.basename(base), L['hashes'][s], freq, dx, len(blob), p)
if __name__=='__main__':
    exe=sys.argv[1]; paks=sorted(set(p[:-5] for d in sys.argv[2].split(';') for p in glob.glob(d+'/*.utoc')))
    ood=Oodle(exe,int(sys.argv[3],16))
    from collections import Counter
    c=Counter(); nodx=0; tot=0; dxbytes=0; uniq=set(); t0=time.time(); pre=Counter()
    for cont,h,f,dx,blen,p in shaders(paks,ood):
        tot+=1; c[FREQ.get(f,f)]+=1
        if dx is None: nodx+=1; continue
        pre[p]+=1; dxbytes+=len(dx); uniq.add(hashlib.sha1(dx).digest())
    print('shaders %d (%s) | no DXIL found %d | unique DXIL %d, %.0f MB | DXIL starts at %s | %.0f s'%(tot,dict(c),nodx,len(uniq),dxbytes/2**20,dict(pre.most_common(4)),time.time()-t0))
